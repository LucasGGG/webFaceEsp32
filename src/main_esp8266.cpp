#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESPAsyncWebServer.h>
#include <ESPAsyncTCP.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Wire.h>
#include <SoftwareSerial.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include "vrx_types.h"
#include "vrx_formatters.h"

// --- Піни ---
#define LED_PIN     2   // D4, активний LOW
#define BUTTON_PIN  0   // D3, BOOT кнопка

// --- SoftwareSerial для STM32: RX=D7(GPIO13), TX=D8(GPIO15) ---
SoftwareSerial stm32Serial(13, 15);

// --- OLED ---
#define OLED_WIDTH  128
#define OLED_HEIGHT 64
#define OLED_RESET  -1
#define OLED_ADDR   0x3C
Adafruit_SSD1306 display(OLED_WIDTH, OLED_HEIGHT, &Wire, OLED_RESET);

// --- Глобальні змінні ---
volatile bool systemActive   = false;
volatile bool shouldShutdown = false;
unsigned long shutdownTime   = 0;
bool stm32_authenticated     = false;

AsyncWebServer server(80);
VRXConfig config;

// --- Дисплей ---
void updateDisplay() {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);

    if (!systemActive) {
        display.setTextSize(1);
        display.setCursor(0, 0);
        display.println("VRX Control");
        display.drawLine(0, 10, 127, 10, SSD1306_WHITE);
        display.setCursor(0, 18);
        display.println("Hold BOOT 3s");
        display.setCursor(0, 30);
        display.println("to activate");
    } else {
        display.setTextSize(1);
        display.setCursor(0, 0);
        display.println("VRX_Config");
        display.drawLine(0, 10, 127, 10, SSD1306_WHITE);

        display.setCursor(0, 14);
        display.print("IP: ");
        display.println(WiFi.softAPIP().toString());

        int clients = WiFi.softAPgetStationNum();
        display.setCursor(0, 26);
        if (clients > 0) {
            display.print("WiFi: ");
            display.print(clients);
            display.println(" connected");
        } else {
            display.println("WiFi: waiting...");
        }

        display.setCursor(0, 38);
        display.print("STM32: ");
        display.println(stm32_authenticated ? "OK" : "no device");

        display.setCursor(0, 50);
        display.println("http://10.0.0.1");
    }

    display.display();
}

// --- Конфігурація (LittleFS JSON) ---
#define CONFIG_FILE "/config.json"

void loadConfig() {
    File f = LittleFS.open(CONFIG_FILE, "r");
    if (!f) {
        Serial.println("Конфіг не знайдено, використовую дефолт");
        config.id          = 0;
        config.crsf        = false;
        config.rotation    = 0;
        config.vrx_type    = "rx5808";
        config.type        = "channel_band";
        config.aux         = 5;
        config.aux_divider = 1;
        for (int i = 0; i < 10; i++) {
            config.frequencies[i] = 5800;
            config.bands[i]       = "A";
            config.channels[i]    = 1;
        }
        return;
    }
    StaticJsonDocument<2048> doc;
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) { Serial.println("Помилка читання конфігу"); return; }

    config.id          = doc["id"]          | 0;
    config.crsf        = doc["crsf"]        | false;
    config.rotation    = doc["rotation"]    | 0;
    config.vrx_type    = doc["vrx_type"]    | "rx5808";
    config.type        = doc["type"]        | "channel_band";
    config.aux         = doc["aux"]         | 5;
    config.aux_divider = doc["aux_divider"] | 1;

    for (int i = 0; i < 10; i++) {
        config.frequencies[i] = doc["freq"][i]    | 5800;
        config.bands[i]       = doc["band"][i]    | "A";
        config.channels[i]    = doc["ch"][i]      | 1;
    }
    Serial.println("Конфігурація завантажена");
}

void saveConfig() {
    StaticJsonDocument<2048> doc;
    doc["id"]          = config.id;
    doc["crsf"]        = config.crsf;
    doc["rotation"]    = config.rotation;
    doc["vrx_type"]    = config.vrx_type;
    doc["type"]        = config.type;
    doc["aux"]         = config.aux;
    doc["aux_divider"] = config.aux_divider;

    JsonArray freq = doc.createNestedArray("freq");
    JsonArray band = doc.createNestedArray("band");
    JsonArray ch   = doc.createNestedArray("ch");
    for (int i = 0; i < 10; i++) {
        freq.add(config.frequencies[i]);
        band.add(config.bands[i]);
        ch.add(config.channels[i]);
    }

    File f = LittleFS.open(CONFIG_FILE, "w");
    if (!f) { Serial.println("Помилка збереження конфігу"); return; }
    serializeJson(doc, f);
    f.close();
    Serial.println("Конфігурація збережена");
}

// --- UART ---
String waitForLineUART(unsigned long timeout) {
    unsigned long start = millis();
    String result = "";
    while (millis() - start < timeout) {
        if (stm32Serial.available()) {
            result = stm32Serial.readStringUntil('\n');
            result.trim();
            break;
        }
        yield();
    }
    return result;
}

bool authenticateSTM32() {
    Serial.println("Відправляю пароль до STM32...");
    while (stm32Serial.available()) stm32Serial.read();
    stm32Serial.println("freeAzov");
    String response = waitForLineUART(500);
    if (response.indexOf("hello mellon!") != -1 || response.indexOf("try help") != -1) {
        Serial.println("Аутентифікація STM32: OK");
        return true;
    }
    Serial.println("STM32 не відповів");
    return false;
}

bool getConfigFromSTM32(VRXConfig &cfg) {
    while (stm32Serial.available()) stm32Serial.read();
    delay(10);

    stm32Serial.println("crsf");
    String crsf_resp = waitForLineUART(200);
    cfg.crsf = crsf_resp.indexOf("crsf 1") != -1;
    while (stm32Serial.available()) stm32Serial.read();
    delay(100);

    stm32Serial.println("set_id");
    String id_resp = waitForLineUART(200);
    int idx = id_resp.indexOf("device id ");
    if (idx != -1) cfg.id = id_resp.substring(idx + 10).toInt();

    stm32Serial.println("set_rotation");
    String rot_resp = waitForLineUART(200);
    idx = rot_resp.indexOf("lcd_rotation ");
    if (idx != -1) cfg.rotation = rot_resp.substring(idx + 13).toInt() == 1 ? 180 : 0;

    stm32Serial.println("vrx_type");
    String vtype_resp = waitForLineUART(200);
    idx = vtype_resp.indexOf("vrx type ");
    if (idx != -1) {
        int vcode = vtype_resp.substring(idx + 9, idx + 10).toInt();
        if (vcode == 0)      cfg.vrx_type = "Skyzone_UART";
        else if (vcode == 1) cfg.vrx_type = "rx5808";
        else if (vcode == 2) cfg.vrx_type = "rapid-fire";
        else if (vcode == 3) cfg.vrx_type = "TBS_Fusion";
        else if (vcode == 4) cfg.vrx_type = "Dec_vrx";
    }

    stm32Serial.println("vrx");
    String vrx_lines[10];
    int vrx_count = 0;
    unsigned long start = millis();
    while (vrx_count < 10 && millis() - start < 500) {
        if (stm32Serial.available()) {
            String line = stm32Serial.readStringUntil('\n');
            line.trim();
            if (line.startsWith("vrx ") && line.indexOf("type") == -1)
                vrx_lines[vrx_count++] = line;
        }
        yield();
    }

    cfg.aux_divider = 0;
    for (int i = 0; i < 10; i++) { cfg.bands[i] = ""; cfg.channels[i] = 0; cfg.frequencies[i] = 0; }

    bool hasFrequencyMode = false;
    for (int i = 0; i < vrx_count; i++) {
        String row = vrx_lines[i].substring(4);
        int values[7] = {0};
        int vi = 0, sp = 0;
        for (int j = 0; j <= (int)row.length(); j++) {
            if (j == (int)row.length() || row[j] == ' ') {
                if (j > sp) {
                    String num = row.substring(sp, j);
                    num.trim();
                    if (num.length() > 0 && vi < 7) values[vi++] = num.toInt();
                }
                sp = j + 1;
            }
        }
        if (values[1] == 0) break;
        cfg.aux_divider++;
        cfg.aux = values[1] + 5;
        int ri = values[0];
        if (ri < 10) {
            if (values[6] != 0 && values[4] == 0 && values[5] == 0) {
                cfg.frequencies[ri] = values[6];
                cfg.bands[ri]       = "";
                cfg.channels[ri]    = 0;
                hasFrequencyMode    = true;
            } else {
                cfg.bands[ri]       = getBandName(values[4]);
                cfg.channels[ri]    = values[5];
                cfg.frequencies[ri] = channelToFrequency(cfg.bands[ri], cfg.channels[ri]);
            }
        }
    }
    cfg.type = hasFrequencyMode ? "frequency" : "channel_band";
    return true;
}

// --- JSON конфіг ---
String getConfigJSON() {
    StaticJsonDocument<2048> doc;
    doc["id"]          = config.id;
    doc["crsf"]        = config.crsf;
    doc["rotation"]    = config.rotation;
    doc["vrx_type"]    = config.vrx_type;
    doc["type"]        = config.type;
    doc["aux"]         = config.aux;
    doc["aux_divider"] = config.aux_divider;

    if (config.type == "frequency") {
        JsonArray frequencies = doc.createNestedArray("frequencies");
        for (int i = 0; i < config.aux_divider; i++) frequencies.add(config.frequencies[i]);
    } else {
        JsonArray bands    = doc.createNestedArray("bands");
        JsonArray channels = doc.createNestedArray("channels");
        for (int i = 0; i < config.aux_divider; i++) {
            bands.add(config.bands[i]);
            channels.add(config.channels[i]);
        }
    }
    String output;
    serializeJson(doc, output);
    return output;
}

bool parseConfigJSON(const String &json) {
    StaticJsonDocument<2048> doc;
    if (deserializeJson(doc, json)) return false;

    config.id          = doc["id"]          | config.id;
    config.crsf        = doc["crsf"]        | config.crsf;
    config.rotation    = doc["rotation"]    | config.rotation;
    config.vrx_type    = doc["vrx_type"]    | config.vrx_type;
    config.type        = doc["type"]        | config.type;
    config.aux         = doc["aux"]         | config.aux;
    config.aux_divider = doc["aux_divider"] | config.aux_divider;

    for (int i = 0; i < 10; i++) { config.frequencies[i] = 0; config.bands[i] = ""; config.channels[i] = 0; }

    if (config.type == "frequency") {
        JsonArray frequencies = doc["frequencies"];
        for (int i = 0; i < (int)frequencies.size() && i < 10; i++) config.frequencies[i] = frequencies[i];
    } else {
        JsonArray bands    = doc["bands"];
        JsonArray channels = doc["channels"];
        for (int i = 0; i < (int)bands.size() && i < 10; i++) {
            config.bands[i]    = bands[i].as<String>();
            config.channels[i] = channels[i];
        }
    }
    return true;
}

// --- STM32 команди ---
String prepareSTM32Commands(const VRXConfig &cfg) {
    String result = "";
    result += "crsf " + String(cfg.crsf ? 1 : 0) + "\n";
    result += "set_id " + String(cfg.id) + "\n";
    result += "set_rotation " + String(cfg.rotation == 180 ? 1 : 0) + "\n";

    int vrx_code = 0;
    if      (cfg.vrx_type == "Skyzone_UART") vrx_code = 0;
    else if (cfg.vrx_type == "rx5808")       vrx_code = 1;
    else if (cfg.vrx_type == "rapid-fire")   vrx_code = 2;
    else if (cfg.vrx_type == "TBS_Fusion")   vrx_code = 3;
    else if (cfg.vrx_type == "Dec_vrx")      vrx_code = 4;
    result += "vrx_type " + String(vrx_code) + "\n";

    int aux_param = cfg.aux - 5;
    for (int i = 0; i < 10; i++) {
        if (i < cfg.aux_divider) {
            result += "vrx " + String(i) + "," + String(aux_param) + "," + String(cfg.aux_divider) + "," + String(i);
            if (cfg.type == "frequency") {
                result += ",0,0," + String(cfg.frequencies[i]);
            } else {
                result += "," + String(getBandIndex(cfg.bands[i])) + "," + String(cfg.channels[i]) + ",0";
            }
        } else {
            result += "vrx " + String(i) + ",0,0,0,0,0,0";
        }
        result += "\n";
    }
    result += "wq\n";
    return result;
}

// --- Вимкнення ---
void shutdownSystem() {
    server.end();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_OFF);
    digitalWrite(LED_PIN, HIGH); // HIGH = вимкнено (активний LOW)
    systemActive   = false;
    shouldShutdown = false;
    updateDisplay();
    Serial.println("Система вимкнена");
}

// --- Веб-сервер ---
void setupWebServer() {
    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
        request->send(LittleFS, "/index.html", "text/html");
    });

    server.on("/config", HTTP_GET, [](AsyncWebServerRequest *request) {
        String json = getConfigJSON();
        StaticJsonDocument<2048> doc;
        deserializeJson(doc, json);
        doc["stm32"] = stm32_authenticated ? "connected" : "not_connected";
        String output;
        serializeJson(doc, output);
        request->send(200, "application/json", output);
    });

    server.on("/config", HTTP_POST, [](AsyncWebServerRequest *request) {}, NULL,
        [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
            String json = "";
            for (size_t i = 0; i < len; i++) json += (char)data[i];

            String resp;
            if (parseConfigJSON(json)) {
                saveConfig();
                String stm32_cmds = prepareSTM32Commands(config);
                bool sent = false;
                if (stm32_authenticated) {
                    while (stm32Serial.available()) stm32Serial.read();
                    delay(10);
                    int s = 0, e = stm32_cmds.indexOf('\n', s);
                    while (e != -1) {
                        String cmd = stm32_cmds.substring(s, e);
                        if (cmd.length() > 0) { stm32Serial.println(cmd); delay(10); sent = true; }
                        s = e + 1; e = stm32_cmds.indexOf('\n', s);
                    }
                    if (sent) {
                        resp = "{\"status\":\"ok\",\"stm32\":\"connected\",\"shutdown\":true}";
                        shouldShutdown = true;
                        shutdownTime   = millis() + 2000;
                    } else {
                        resp = "{\"status\":\"ok\",\"stm32\":\"connected\"}";
                    }
                } else {
                    resp = "{\"status\":\"ok\",\"stm32\":\"not_connected\"}";
                }
            } else {
                resp = "{\"status\":\"error\",\"stm32\":\"" + String(stm32_authenticated ? "connected" : "not_connected") + "\"}";
            }
            request->send(200, "application/json", resp);
        });
}

// --- Активація ---
void activateSystem() {
    Serial.println("Активація системи...");
    systemActive = true;
    updateDisplay();

    stm32_authenticated = authenticateSTM32();
    if (stm32_authenticated) {
        if (getConfigFromSTM32(config)) {
            saveConfig();
        }
    } else {
        Serial.println("STM32 не підключений, використовую збережену конфігурацію");
    }

    IPAddress apIP(10, 0, 0, 1);
    WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
    WiFi.softAP("VRX_Config", "freeAzov");
    Serial.print("AP IP: "); Serial.println(WiFi.softAPIP());

    setupWebServer();
    server.begin();
    Serial.println("Веб-сервер запущено!");
    updateDisplay();
}

// --- Setup ---
void setup() {
    Serial.begin(115200);
    stm32Serial.begin(115200);
    delay(1000);
    Serial.println("\nVRX Control (ESP8266)");

    Wire.begin(14, 12); // SDA=D5(GPIO14), SCL=D6(GPIO12)
    if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
        Serial.println("SSD1306 не знайдено");
    } else {
        Serial.println("SSD1306 ініціалізовано");
    }

    if (!LittleFS.begin()) {
        Serial.println("Помилка монтування LittleFS");
    } else {
        Serial.println("LittleFS змонтовано");
        loadConfig();
    }

    pinMode(BUTTON_PIN, INPUT_PULLUP);
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, HIGH); // HIGH = вимкнено (активний LOW)

    updateDisplay();
}

// --- Loop ---
void loop() {
    static unsigned long buttonDownTime  = 0;
    static bool          buttonWasDown   = false;
    static unsigned long lastBlink       = 0;
    static bool          ledState        = false;
    static unsigned long lastDisplayUpd  = 0;

    if (millis() - lastDisplayUpd > 1000) {
        updateDisplay();
        lastDisplayUpd = millis();
    }

    if (shouldShutdown && millis() >= shutdownTime) {
        shutdownSystem();
        return;
    }

    if (!systemActive) {
        digitalWrite(LED_PIN, HIGH); // вимкнено
        if (digitalRead(BUTTON_PIN) == LOW) {
            if (!buttonWasDown) { buttonDownTime = millis(); buttonWasDown = true; }
            else if (millis() - buttonDownTime > 3000) {
                Serial.println("Запускаємо систему!");
                activateSystem();
                buttonWasDown = false;
            }
        } else {
            buttonWasDown = false;
        }
    } else {
        // Миготіння LED (активний LOW: LOW=увімкнено, HIGH=вимкнено)
        unsigned long now = millis();
        if (now - lastBlink > 250) {
            ledState = !ledState;
            digitalWrite(LED_PIN, ledState ? LOW : HIGH);
            lastBlink = now;
        }
    }
}
