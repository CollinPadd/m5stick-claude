#include <M5StickCPlus.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <SPIFFS.h>
#include <driver/i2s.h>

#include "secrets.h"   // gitignored; see secrets.h.example

const char* MODEL       = "claude-haiku-4-5-20251001";
const char* CLAUDE_URL  = "https://api.anthropic.com/v1/messages";
const char* ELEVEN_HOST = "api.elevenlabs.io";
const char* MEM_FILE    = "/mem.txt";

#define MIC_CLK     0
#define MIC_DATA    34
#define SAMPLE_RATE 16000
#define MAX_SECS    3
#define WAV_HEADER  44
#define MAX_AUDIO   (SAMPLE_RATE * MAX_SECS * 2)
#define MAX_WAV     (WAV_HEADER + MAX_AUDIO)

static uint8_t* wavBuf   = nullptr;
static size_t   wavBytes = 0;

// ── color palette ─────────────────────────────────────────────────────────────
#define C_BG      0x0000
#define C_HDR     0x0841
#define C_SEP     0x2965
#define C_ACCENT  0x07FF
#define C_TEXT    0xFFFF
#define C_DIM     0x528A
#define C_GREEN   0x0560
#define C_RED     0xF800
#define C_YELLOW  0xFFE0
#define C_MAGENTA 0xF81F

#define HDR_H  16
#define FTR_Y  119
#define FTR_H  16
#define CONT_Y (HDR_H + 2)

// ── conversation history ──────────────────────────────────────────────────────
// Keeps last MAX_HIST messages so Claude remembers the thread within a session.
// Each message trimmed to MSG_MAX chars to bound RAM. Cleared on reboot.
#define MAX_HIST 6    // 3 exchanges
#define MSG_MAX  220  // chars per message

struct Message { bool isUser; String content; };
static Message history[MAX_HIST];
static int     histCount    = 0;
static int     reqCount     = 0;
static String  lastError    = "";

void addToHistory(bool isUser, const String& content) {
    if (histCount >= MAX_HIST) {
        // Drop oldest exchange (2 messages) to make room
        for (int i = 0; i < MAX_HIST - 2; i++) history[i] = history[i + 2];
        histCount -= 2;
    }
    history[histCount].isUser  = isUser;
    history[histCount].content = content.length() > MSG_MAX
                                 ? content.substring(0, MSG_MAX) : content;
    histCount++;
}

void clearHistory() { histCount = 0; reqCount = 0; lastError = ""; }

// Build the "messages" JSON array from history + new user message
String buildMessages(const String& userMsg) {
    auto esc = [](String s) -> String {
        s.replace("\\","\\\\"); s.replace("\"","\\\""); s.replace("\n","\\n");
        return s;
    };
    String j = "[";
    for (int i = 0; i < histCount; i++) {
        if (i > 0) j += ",";
        j += String("{\"role\":\"") + (history[i].isUser ? "user" : "assistant")
           + "\",\"content\":\"" + esc(history[i].content) + "\"}";
    }
    if (histCount > 0) j += ",";
    j += "{\"role\":\"user\",\"content\":\"" + esc(userMsg) + "\"}]";
    return j;
}

// ── persistent memory ─────────────────────────────────────────────────────────
// DSL: [1|0][key]=[csv]; 1=active 0=archive. L=likes S=style U=facts H=history G=goals
static String memBlob  = "";
static bool   spiffsOk = false;

void saveMem(const String& blob) { (void)blob; }  // session-only for now
void clearMem() { memBlob = ""; }

String activeMem() {
    if (memBlob.isEmpty()) return "";
    String r = "";
    int start = 0;
    while (start < (int)memBlob.length()) {
        int end = memBlob.indexOf(';', start);
        if (end == -1) end = memBlob.length();
        String s = memBlob.substring(start, end); s.trim();
        if (s.startsWith("1") && s.length() > 1) {
            if (r.length()) r += ";";
            r += s.substring(1);
        }
        start = end + 1;
    }
    return r;
}

// ── prompts ───────────────────────────────────────────────────────────────────
const char* PROMPTS[] = {
    "Short joke, one sentence.",
    "Meaning of life, exactly 10 words.",
    "Cool space fact, one sentence.",
    "Fun word and its definition.",
    "Motivational quote, 10 words or less.",
};
const int PROMPT_COUNT = sizeof(PROMPTS) / sizeof(PROMPTS[0]);
int  promptIdx       = 0;
bool showingResponse = false;

// ── screen dim / sleep ────────────────────────────────────────────────────────
static unsigned long lastActivity = 0;
static bool          dimmed       = false;
#define DIM_MS   60000
#define SLEEP_MS 180000

void wake() {
    if (dimmed) { M5.Axp.ScreenBreath(15); dimmed = false; }
    lastActivity = millis();
}

// ── battery / device stats ────────────────────────────────────────────────────
int battPct() {
    float v = M5.Axp.GetBatVoltage();
    int p = (int)((v - 3.0f) / 1.2f * 100.0f);
    return p < 0 ? 0 : p > 100 ? 100 : p;
}

// Device stats included in every system prompt — lets Claude notice issues
String deviceStats() {
    return "heap:" + String(ESP.getFreeHeap() / 1024) + "KB,"
           "bat:"  + String(battPct())        + "%,"
           "rssi:" + String(WiFi.RSSI())      + "dBm,"
           "reqs:" + String(reqCount);
}

// ── UI chrome ─────────────────────────────────────────────────────────────────
void drawBattery(int x, int y) {
    int pct = battPct();
    uint16_t col = pct > 50 ? C_GREEN : pct > 20 ? C_YELLOW : C_RED;
    int fill = (pct * 10) / 100;
    M5.Lcd.drawRect(x, y + 1, 13, 7, C_DIM);
    M5.Lcd.fillRect(x + 13, y + 3, 2, 3, C_DIM);
    if (fill > 0) M5.Lcd.fillRect(x + 1, y + 2, fill, 5, col);
    M5.Lcd.setTextColor(col, C_HDR);
    M5.Lcd.setCursor(x + 16, y + 1);
    M5.Lcd.printf("%d%%", pct);
}

void drawHeader(const char* title, bool showMem = false) {
    M5.Lcd.fillRect(0, 0, 240, HDR_H, C_HDR);
    M5.Lcd.drawFastHLine(0, HDR_H, 240, C_SEP);
    M5.Lcd.setTextSize(1);
    M5.Lcd.setTextColor(C_ACCENT, C_HDR);
    M5.Lcd.setCursor(5, 5); M5.Lcd.print(title);
    if (showMem) {
        M5.Lcd.setTextColor(C_MAGENTA, C_HDR);
        M5.Lcd.setCursor(90, 5); M5.Lcd.print("MEM");
    }
    if (histCount > 0) {
        M5.Lcd.setTextColor(C_DIM, C_HDR);
        M5.Lcd.setCursor(125, 5);
        M5.Lcd.printf("H:%d", histCount / 2);  // show exchange count
    }
    drawBattery(188, 4);
}

void drawFooter(const char* left, const char* right = "") {
    M5.Lcd.drawFastHLine(0, FTR_Y - 1, 240, C_SEP);
    M5.Lcd.fillRect(0, FTR_Y, 240, FTR_H, C_HDR);
    M5.Lcd.setTextSize(1);
    M5.Lcd.setTextColor(0xC618, C_HDR);
    M5.Lcd.setCursor(5, FTR_Y + 5); M5.Lcd.print(left);
    if (strlen(right) > 0) {
        M5.Lcd.setCursor(240 - strlen(right) * 6 - 5, FTR_Y + 5);
        M5.Lcd.print(right);
    }
}

void cls() {
    M5.Lcd.fillScreen(C_BG);
    M5.Lcd.setTextSize(1);
    M5.Lcd.setTextWrap(true);
}

// ── screens ───────────────────────────────────────────────────────────────────
void showHome() {
    cls();
    drawHeader("CLAUDE", !memBlob.isEmpty());
    drawFooter("[A] Speak", "[B] Ask/Next");
    M5.Lcd.setTextColor(C_DIM, C_BG);
    M5.Lcd.setCursor(5, CONT_Y + 2);
    M5.Lcd.printf("Preset %d/%d", promptIdx + 1, PROMPT_COUNT);
    M5.Lcd.drawFastHLine(5, CONT_Y + 13, 230, C_HDR);
    M5.Lcd.setTextColor(C_TEXT, C_BG);
    M5.Lcd.setTextWrap(true);
    M5.Lcd.setCursor(5, CONT_Y + 17);
    M5.Lcd.println(PROMPTS[promptIdx]);
}

void showResponse(const String& text) {
    cls();
    drawHeader("CLAUDE", !memBlob.isEmpty());
    drawFooter("[A] Speak again", "[B] Menu");
    M5.Lcd.setTextColor(C_ACCENT, C_BG);
    M5.Lcd.setCursor(5, CONT_Y + 2); M5.Lcd.println("Response:");
    M5.Lcd.drawFastHLine(5, CONT_Y + 13, 230, C_HDR);
    M5.Lcd.setTextColor(C_TEXT, C_BG);
    M5.Lcd.setTextWrap(true);
    M5.Lcd.setCursor(5, CONT_Y + 17);
    M5.Lcd.print(text.length() > 300 ? text.substring(0, 300) + "..." : text);
}

void showStatus(const char* label, const char* msg, uint16_t col = C_ACCENT) {
    cls(); drawHeader("CLAUDE");
    M5.Lcd.setTextColor(col, C_BG);
    M5.Lcd.setCursor(5, CONT_Y + 2); M5.Lcd.println(label);
    M5.Lcd.drawFastHLine(5, CONT_Y + 13, 230, C_HDR);
    M5.Lcd.setTextColor(C_DIM, C_BG);
    M5.Lcd.setCursor(5, CONT_Y + 17); M5.Lcd.println(msg);
}

void showSaid(const String& text) {
    cls(); drawHeader("YOU SAID");
    drawFooter("Sending to Claude...");
    M5.Lcd.setTextColor(C_TEXT, C_BG);
    M5.Lcd.setTextWrap(true);
    M5.Lcd.setCursor(5, CONT_Y + 8);
    M5.Lcd.print(text.length() > 160 ? text.substring(0, 160) + "..." : text);
}

void showDebug() {
    cls();
    drawHeader("DEBUG");
    drawFooter("Any button to exit");
    int y = CONT_Y + 4;
    auto row = [&](const char* label, String val, uint16_t col = C_TEXT) {
        M5.Lcd.setTextColor(C_DIM, C_BG); M5.Lcd.setCursor(5, y); M5.Lcd.print(label);
        M5.Lcd.setTextColor(col,   C_BG); M5.Lcd.setCursor(70, y); M5.Lcd.println(val);
        y += 12;
    };
    int bat = battPct();
    row("Heap:",    String(ESP.getFreeHeap() / 1024) + " KB");
    row("Battery:", String(bat) + "%", bat < 20 ? C_RED : C_GREEN);
    row("WiFi:",    String(WiFi.RSSI()) + " dBm",
                    WiFi.RSSI() > -70 ? C_GREEN : WiFi.RSSI() > -85 ? C_YELLOW : C_RED);
    row("Requests:",String(reqCount));
    row("History:", String(histCount / 2) + " exchanges");
    row("Memory:",  memBlob.isEmpty() ? "none" : "active");
    if (lastError.length()) {
        M5.Lcd.setTextColor(C_RED, C_BG);
        M5.Lcd.setCursor(5, y); M5.Lcd.print("Err: ");
        M5.Lcd.setTextColor(C_DIM, C_BG);
        M5.Lcd.print(lastError.substring(0, 28));
    }
}

void drawRecording(int sec) {
    if (sec == 0) {
        cls(); drawHeader("RECORDING"); drawFooter("Release A to send");
        M5.Lcd.setTextColor(C_RED, C_BG);
        M5.Lcd.setCursor(5, CONT_Y + 4); M5.Lcd.print("Listening...");
        M5.Lcd.drawRect(5, CONT_Y + 50, 230, 10, C_DIM);
    }
    int fill = (sec * 228) / MAX_SECS;
    M5.Lcd.fillRect(6, CONT_Y + 51, fill, 8, sec < MAX_SECS - 1 ? C_ACCENT : C_RED);
    M5.Lcd.fillRect(5, CONT_Y + 65, 100, 10, C_BG);
    M5.Lcd.setTextColor(C_DIM, C_BG);
    M5.Lcd.setCursor(5, CONT_Y + 65);
    M5.Lcd.printf("%ds / %ds", sec, MAX_SECS);
}

// ── microphone ────────────────────────────────────────────────────────────────
void micSetup() {
    i2s_config_t cfg = {
        .mode             = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_PDM),
        .sample_rate      = SAMPLE_RATE,
        .bits_per_sample  = I2S_BITS_PER_SAMPLE_16BIT,
        .channel_format   = I2S_CHANNEL_FMT_ONLY_RIGHT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = 0,
        .dma_buf_count    = 4,
        .dma_buf_len      = 256,
        .use_apll         = false,
    };
    i2s_pin_config_t pins = {
        .bck_io_num   = I2S_PIN_NO_CHANGE,
        .ws_io_num    = MIC_CLK,
        .data_out_num = I2S_PIN_NO_CHANGE,
        .data_in_num  = MIC_DATA,
    };
    i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
    i2s_set_pin(I2S_NUM_0, &pins);
}

void buildWavHeader(uint32_t audioBytes) {
    uint32_t cs = audioBytes+36, fs = 16, sr = SAMPLE_RATE, br = SAMPLE_RATE*2;
    uint16_t af=1, ch=1, ba=2, bps=16;
    memcpy(wavBuf+ 0,"RIFF",4); memcpy(wavBuf+ 4,&cs, 4);
    memcpy(wavBuf+ 8,"WAVE",4); memcpy(wavBuf+12,"fmt ",4);
    memcpy(wavBuf+16,&fs,4);    memcpy(wavBuf+20,&af, 2);
    memcpy(wavBuf+22,&ch,2);    memcpy(wavBuf+24,&sr, 4);
    memcpy(wavBuf+28,&br,4);    memcpy(wavBuf+32,&ba, 2);
    memcpy(wavBuf+34,&bps,2);   memcpy(wavBuf+36,"data",4);
    memcpy(wavBuf+40,&audioBytes,4);
}

bool recordHold() {
    wavBuf = (uint8_t*)malloc(MAX_WAV);
    if (!wavBuf) {
        showStatus("ERROR", "Out of memory!", C_RED); delay(2000); return false;
    }
    drawRecording(0);
    size_t totalRead = 0;
    unsigned long startMs = millis();
    int lastSec = -1;
    while (totalRead < MAX_AUDIO) {
        M5.update();
        if (!M5.BtnA.isPressed()) break;
        int sec = (millis() - startMs) / 1000;
        if (sec != lastSec) { lastSec = sec; drawRecording(sec); }
        size_t br = 0;
        i2s_read(I2S_NUM_0, wavBuf + WAV_HEADER + totalRead,
                 min((size_t)512, MAX_AUDIO - totalRead), &br, pdMS_TO_TICKS(200));
        totalRead += br;
    }
    buildWavHeader(totalRead);
    wavBytes = WAV_HEADER + totalRead;
    return totalRead > 0;
}

// ── ElevenLabs STT ────────────────────────────────────────────────────────────
String transcribe() {
    showStatus("TRANSCRIBING", "Sending audio...", C_YELLOW);
    const char* boundary = "----Boundary7MA4YW";
    String partA = String("--") + boundary + "\r\n"
        "Content-Disposition: form-data; name=\"model_id\"\r\nContent-Type: \r\n\r\nscribe_v1\r\n"
        "--" + boundary + "\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n";
    String partB = String("\r\n--") + boundary + "--\r\n";
    size_t totalLen = partA.length() + wavBytes + partB.length();

    WiFiClientSecure client;
    client.setInsecure(); client.setTimeout(15000);
    if (!client.connect(ELEVEN_HOST, 443)) {
        free(wavBuf); wavBuf = nullptr; return "Connect error";
    }
    client.println("POST /v1/speech-to-text HTTP/1.0");
    client.println("Host: api.elevenlabs.io");
    client.println("xi-api-key: " + String(ELEVENLABS_KEY));
    client.print("Content-Type: multipart/form-data; boundary="); client.println(boundary);
    client.println("Content-Length: " + String(totalLen));
    client.println("Connection: close"); client.println();
    client.print(partA);
    size_t sent = 0;
    while (sent < wavBytes) {
        size_t chunk = min((size_t)1024, wavBytes - sent);
        client.write(wavBuf + sent, chunk); sent += chunk;
    }
    client.print(partB);
    free(wavBuf); wavBuf = nullptr;  // free before reading response

    unsigned long deadline = millis() + 20000;
    while (!client.available()) {
        if (millis() > deadline) { client.stop(); return "Timeout"; }
        delay(10);
    }
    while (client.available()) {
        String line = client.readStringUntil('\n');
        if (line == "\r" || line == "") break;
    }
    String body = client.readString(); client.stop();
    int j = body.indexOf('{');
    if (j < 0) return "No JSON";
    body = body.substring(j);
    JsonDocument doc;
    if (deserializeJson(doc, body) != DeserializationError::Ok) return "Parse err";
    if (doc["text"].isNull()) return "API err";
    return doc["text"].as<String>();
}

// ── Claude ────────────────────────────────────────────────────────────────────
String askClaude(const String& prompt) {
    showStatus("ASKING CLAUDE", "Thinking...", C_ACCENT);
    reqCount++;

    String mem  = activeMem();
    String stats = deviceStats();

    // System prompt includes: display constraint + memory DSL + device stats
    // Claude can use stats to self-diagnose (low heap, weak WiFi, etc.)
    String sys =
        "You are on M5StickC Plus (300 char display). No markdown. "
        "After EVERY reply append |||[DSL]. "
        "DSL: [1|0][key]=[csv]; L=likes,S=style,U=facts,H=history. 1=active,0=archive,max 120 chars. "
        "If device stats suggest a problem, mention it briefly. "
        "Stats:[" + stats + "]";
    if (mem.length() > 0) sys += " Mem:" + mem;

    String escSys = sys;
    escSys.replace("\\","\\\\"); escSys.replace("\"","\\\"");

    String messages = buildMessages(prompt);

    String body = String("{\"model\":\"") + MODEL +
        "\",\"system\":\"" + escSys + "\","
        "\"max_tokens\":180,"
        "\"messages\":" + messages + "}";

    WiFiClientSecure* tls = new WiFiClientSecure;
    tls->setInsecure();
    HTTPClient https;
    https.begin(*tls, CLAUDE_URL);
    https.addHeader("Content-Type",      "application/json");
    https.addHeader("x-api-key",         ANTHROPIC_KEY);
    https.addHeader("anthropic-version", "2023-06-01");

    int code = https.POST(body);
    String result;
    if (code == 200) {
        JsonDocument doc;
        if (deserializeJson(doc, https.getString()) == DeserializationError::Ok) {
            String raw = doc["content"][0]["text"].as<String>();
            int sep = raw.indexOf("|||");
            if (sep >= 0) {
                result = raw.substring(0, sep); result.trim();
                String newMem = raw.substring(sep + 3); newMem.trim();
                if (newMem.length() > 0 && newMem.length() < 300) {
                    memBlob = newMem; saveMem(memBlob);
                }
            } else {
                result = raw;
            }
        } else { result = "JSON error"; }
    } else {
        result = "HTTP " + String(code);
        lastError = result;
    }
    https.end(); delete tls;
    return result;
}

// ── voice flow ────────────────────────────────────────────────────────────────
void handleVoice() {
    if (!recordHold()) { showHome(); return; }
    String transcript = transcribe();
    bool ok = transcript.length() > 0
           && !transcript.startsWith("Connect")
           && !transcript.startsWith("Timeout")
           && !transcript.startsWith("No JSON")
           && !transcript.startsWith("Parse")
           && !transcript.startsWith("API");
    if (!ok) {
        lastError = transcript;
        showStatus("STT ERROR", transcript.c_str(), C_RED);
        delay(2500); showHome(); wake(); return;
    }
    addToHistory(true, transcript);
    showSaid(transcript);
    delay(800);
    String response = askClaude(transcript);
    addToHistory(false, response);
    showResponse(response);
    showingResponse = true;
    wake();
}

// ── setup / loop ──────────────────────────────────────────────────────────────
void setup() {
    M5.begin();
    M5.Lcd.setRotation(3);
    M5.Lcd.setTextWrap(true);
    M5.Axp.ScreenBreath(15);
    cls();
    drawHeader("CLAUDE");
    M5.Lcd.setTextColor(C_DIM, C_BG);
    M5.Lcd.setCursor(5, CONT_Y + 4);  M5.Lcd.println("Starting...");

    spiffsOk = SPIFFS.begin(true);

    M5.Lcd.setCursor(5, CONT_Y + 16); M5.Lcd.println("Connecting WiFi...");
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 40) {
        delay(500); M5.Lcd.print("."); attempts++;
    }
    if (WiFi.status() != WL_CONNECTED) {
        showStatus("ERROR", "WiFi failed!", C_RED);
        while (true) delay(1000);
    }
    micSetup();
    M5.Lcd.setTextColor(C_GREEN, C_BG);
    M5.Lcd.setCursor(5, CONT_Y + 40); M5.Lcd.println("Ready!");
    delay(600);
    lastActivity = millis();
    showHome();
}

static unsigned long btnBPressedAt = 0;
static bool          inDebug       = false;

void loop() {
    M5.update();
    unsigned long idle = millis() - lastActivity;

    // Deep sleep after 3 min
    if (idle > SLEEP_MS) {
        cls();
        M5.Axp.ScreenBreath(7);
        M5.Lcd.setTextColor(C_DIM, C_BG);
        M5.Lcd.setCursor(5, 55); M5.Lcd.println("  Sleeping...");
        M5.Lcd.setCursor(5, 70); M5.Lcd.println("  Press A to wake");
        delay(1000);
        M5.Axp.ScreenBreath(0);
        esp_sleep_enable_ext0_wakeup(GPIO_NUM_37, 0);
        esp_deep_sleep_start();
    }

    if (!dimmed && idle > DIM_MS)  { M5.Axp.ScreenBreath(7); dimmed = true; }
    if (dimmed && (M5.BtnA.wasPressed() || M5.BtnB.wasPressed())) {
        wake(); showHome(); return;
    }

    // Debug screen — exit on any press
    if (inDebug) {
        if (M5.BtnA.wasPressed() || M5.BtnB.wasPressed()) {
            inDebug = false; wake(); showHome();
        }
        return;
    }

    if (showingResponse) {
        if (M5.BtnA.wasPressed()) { wake(); showingResponse = false; handleVoice(); }
        if (M5.BtnB.wasPressed()) { wake(); showingResponse = false; showHome(); }
        return;
    }

    // A = speak
    if (M5.BtnA.wasPressed()) { wake(); handleVoice(); }

    // B: short=ask preset, hold 700ms=next preset, hold 3s=debug screen
    if (M5.BtnB.wasPressed()) { wake(); btnBPressedAt = millis(); }
    if (M5.BtnB.wasReleased()) {
        unsigned long held = millis() - btnBPressedAt;
        if (held < 700) {
            String prompt = PROMPTS[promptIdx];
            addToHistory(true, prompt);
            String resp = askClaude(prompt);
            addToHistory(false, resp);
            showResponse(resp);
            showingResponse = true;
        } else if (held < 3000) {
            promptIdx = (promptIdx + 1) % PROMPT_COUNT;
            showHome();
        } else {
            inDebug = true;
            showDebug();
        }
        btnBPressedAt = 0;
        wake();
    }

    delay(20);
}
