#include <Arduino.h>
#include <M5Cardputer.h>
#include <WiFi.h>
#include <SPI.h>
#include <SD.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <vector>

#include <AudioFileSourceICYStream.h>
#include <AudioFileSourceBuffer.h>
#include <AudioGeneratorMP3.h>

#include "config.h"
#include "eq.h"
#include "stations.h"
#include "AudioOutputM5SpeakerEQ.h"

// ============================================================================
// Types & State
// ============================================================================

enum AppScreen {
    SCREEN_PLAYER = 0,
    SCREEN_STATIONS,
    SCREEN_SEARCH_INPUT,
    SCREEN_SEARCH_RESULTS,
    SCREEN_EQ,
    SCREEN_WIFI_LIST,
    SCREEN_WIFI_PASS
};

enum StreamState {
    STATE_NO_WIFI = 0,
    STATE_WIFI_CONNECTING,
    STATE_CONNECTING,
    STATE_BUFFERING,
    STATE_PLAYING,
    STATE_PAUSED,
    STATE_ERROR
};

enum AudioCmdType {
    CMD_NONE = 0,
    CMD_PLAY,
    CMD_STOP,
    CMD_RECONNECT
};

struct WifiEntry {
    String ssid;
    int32_t rssi;
    bool locked;
};

static M5Canvas canvas(&M5Cardputer.Display);
static Preferences prefs;

// Dual-core synchronization
static SemaphoreHandle_t stateMutex = nullptr;
static TaskHandle_t audioTaskHandle = nullptr;

// Audio command mailbox (written by UI Core 1, consumed by Audio Core 0)
static volatile AudioCmdType pendingCmd = CMD_NONE;
static String pendingUrl = "";
static String pendingName = "";

// Audio pipeline (owned exclusively by Audio Task on Core 0)
static AudioOutputM5SpeakerEQ* audioOut = nullptr;
static AudioFileSourceICYStream* audioFile = nullptr;
static AudioFileSourceBuffer* audioBuff = nullptr;
static AudioGeneratorMP3* mp3 = nullptr;

// Shared status snapshot (protected by stateMutex)
static volatile StreamState streamState = STATE_NO_WIFI;
static String streamTitle = "Ready";
static String streamBitrate = "";
static String errorMsg = "";
static bool titleChanged = false;

// Stations (UI thread)
static std::vector<RadioStation> stations;
static int currentStationIdx = 0;
static int stationCursor = 0;
static int stationScroll = 0;
static bool sdLoaded = false;

// Online Radio Browser search state
static String searchQuery = "";
static std::vector<RadioStation> searchResults;
static int searchCursor = 0;
static int searchScroll = 0;
static bool isSearching = false;
static String searchStatusMsg = "";
static String toastMsg = "";
static uint32_t toastUntil = 0;
static const int MAX_FAVORITES = 16;

// UI & playback state
static AppScreen currentScreen = SCREEN_PLAYER;
static int volume = DEFAULT_VOLUME;
static bool isMuted = false;
static uint8_t eqSelectedBand = 0;
static bool uiDirty = true;

// Visualizer peak hold
static uint8_t vizPeaks[VIZ_BARS] = {0};
static uint32_t lastVizPeakDrop = 0;

// Marquee scroll
static int marqueeOffset = 0;
static uint32_t lastMarqueeTick = 0;

// WiFi state
static String savedSsid = "";
static String savedPass = "";
static std::vector<WifiEntry> wifiList;
static int wifiCursor = 0;
static int wifiScroll = 0;
static String wifiTargetSsid = "";
static String wifiInputPass = "";
static uint32_t wifiConnectStart = 0;
static bool wifiScanning = false;

// Timers
static uint32_t lastUiDraw = 0;
static uint32_t lastCursorBlink = 0;
static int lastBatteryPct = 100;
static uint32_t lastBatteryCheck = 0;

// ============================================================================
// Thread-safe status helpers
// ============================================================================

static void setStatus(StreamState st, const String* title = nullptr, const String* br = nullptr) {
    if (!stateMutex) return;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        streamState = st;
        if (title) {
            streamTitle = *title;
            titleChanged = true;
        }
        if (br) {
            streamBitrate = *br;
        }
        xSemaphoreGive(stateMutex);
    }
}

static void getStatusSnapshot(StreamState& outState, String& outTitle, String& outBr, bool& outResetMarquee) {
    outState = streamState;
    outTitle = "";
    outBr = "";
    outResetMarquee = false;
    if (!stateMutex) return;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        outState = streamState;
        outTitle = streamTitle;
        outBr = streamBitrate;
        outResetMarquee = titleChanged;
        titleChanged = false;
        xSemaphoreGive(stateMutex);
    }
}

static void sendAudioCmd(AudioCmdType cmd, const String& url = "", const String& name = "") {
    if (!stateMutex) return;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        pendingUrl = url;
        pendingName = name;
        pendingCmd = cmd;
        xSemaphoreGive(stateMutex);
    }
}

static void requestStopStreamSync(uint32_t waitMs = 400) {
    sendAudioCmd(CMD_STOP);
    uint32_t start = millis();
    while (pendingCmd != CMD_NONE && (millis() - start) < waitMs) {
        delay(5);
    }
}

// ============================================================================
// Audio Callbacks (run on Core 0 inside Audio Task)
// ============================================================================

static void mdCallback(void* cbData, const char* type, bool isUnicode, const char* str) {
    (void)cbData;
    (void)isUnicode;
    if (!type || !str) return;

    if (strcmp(type, "StreamTitle") == 0) {
        String s(str);
        s.trim();
        if (s.length() > 0) {
            setStatus(streamState, &s, nullptr);
        }
    } else if (strcmp(type, "icy-br") == 0) {
        String br(str);
        br.trim();
        if (br.length() > 0) {
            br += "k";
            setStatus(streamState, nullptr, &br);
        }
    }
}

static void statusCallback(void* cbData, int code, const char* str) {
    (void)cbData;
    if (code == 257) {
        setStatus(STATE_BUFFERING);
    } else if (code == 2) {
        String msg = str ? String(str) : String("Stream error");
        setStatus(STATE_ERROR, &msg, nullptr);
    }
}

// ============================================================================
// Core 0 Audio Pipeline (completely decoupled from UI & keyboard!)
// ============================================================================

static void audioStopInternal() {
    if (mp3) {
        if (mp3->isRunning()) mp3->stop();
        delete mp3;
        mp3 = nullptr;
    }
    if (audioBuff) {
        delete audioBuff;
        audioBuff = nullptr;
    }
    if (audioFile) {
        delete audioFile;
        audioFile = nullptr;
    }
    if (audioOut) {
        audioOut->stop();
    }
}

static void audioStartInternal(const String& url, const String& name) {
    audioStopInternal();

    String emptyBr = "";
    if (WiFi.status() != WL_CONNECTED) {
        String msg = "Press [W] to setup WiFi";
        setStatus(STATE_NO_WIFI, &msg, &emptyBr);
        return;
    }

    String tuningMsg = "Connecting...";
    setStatus(STATE_CONNECTING, &tuningMsg, &emptyBr);

    audioFile = new AudioFileSourceICYStream(url.c_str());
    audioFile->RegisterMetadataCB(mdCallback, nullptr);
    audioFile->RegisterStatusCB(statusCallback, nullptr);

    audioBuff = new AudioFileSourceBuffer(audioFile, AUDIO_BUFFER_SIZE);

    mp3 = new AudioGeneratorMP3();
    mp3->RegisterStatusCB(statusCallback, nullptr);

    if (mp3->begin(audioBuff, audioOut)) {
        setStatus(STATE_BUFFERING, &name, nullptr);
    } else {
        audioStopInternal();
        String err = "Tap [R] to retry";
        setStatus(STATE_ERROR, &err, nullptr);
    }
}

static void audioTask(void* param) {
    (void)param;
    String activeUrl = "";
    String activeName = "";
    uint32_t lastReconnect = 0;

    for (;;) {
        // Check for commands from UI thread
        AudioCmdType cmd = CMD_NONE;
        String cmdUrl, cmdName;
        if (pendingCmd != CMD_NONE) {
            if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                cmd = pendingCmd;
                cmdUrl = pendingUrl;
                cmdName = pendingName;
                pendingCmd = CMD_NONE;
                xSemaphoreGive(stateMutex);
            }
        }

        if (cmd == CMD_STOP) {
            audioStopInternal();
            if (streamState != STATE_WIFI_CONNECTING && streamState != STATE_NO_WIFI) {
                setStatus(STATE_PAUSED);
            }
        } else if (cmd == CMD_PLAY) {
            activeUrl = cmdUrl;
            activeName = cmdName;
            audioStartInternal(activeUrl, activeName);
        } else if (cmd == CMD_RECONNECT) {
            if (activeUrl.length() > 0) {
                audioStartInternal(activeUrl, activeName);
            }
        }

        // Pump MP3 decoder on Core 0 without ever stalling UI/keyboard on Core 1
        if (mp3 && mp3->isRunning()) {
            if (!mp3->loop()) {
                audioStopInternal();
                String lostMsg = "Stream lost - retrying...";
                setStatus(STATE_ERROR, &lostMsg, nullptr);
                lastReconnect = millis();
            } else {
                if (streamState == STATE_BUFFERING || streamState == STATE_CONNECTING) {
                    setStatus(STATE_PLAYING);
                }
            }
            // Brief yield so WiFi stack & watchdog stay silky smooth
            vTaskDelay(1);
        } else if (streamState == STATE_ERROR && activeUrl.length() > 0 && WiFi.status() == WL_CONNECTED) {
            if (millis() - lastReconnect > 4000) {
                lastReconnect = millis();
                audioStartInternal(activeUrl, activeName);
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        } else {
            // Idle when paused/no WiFi
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
}

// ============================================================================
// Persistence (NVS Preferences)
// ============================================================================

static void loadPreferences() {
    prefs.begin(PREFS_NAMESPACE, true);
    savedSsid = prefs.getString("ssid", "");
    savedPass = prefs.getString("pass", "");
    volume = prefs.getInt("vol", DEFAULT_VOLUME);
    if (volume < 0) volume = 0;
    if (volume > MAX_VOLUME) volume = MAX_VOLUME;

    currentStationIdx = prefs.getInt("stn", 0);

    uint8_t eqPreset = prefs.getUChar("eq_pre", 0);
    int8_t eqGains[EQ_BANDS];
    for (int i = 0; i < EQ_BANDS; i++) {
        String key = "eq_b" + String(i);
        eqGains[i] = prefs.getChar(key.c_str(), 0);
    }
    prefs.end();

    if (audioOut) {
        if (eqPreset < EQ_PRESET_CUSTOM) {
            audioOut->eq().applyPreset(eqPreset);
        } else {
            audioOut->eq().setAllGains(eqGains, EQ_PRESET_CUSTOM);
        }
    }
}

static void saveWifiPrefs(const String& ssid, const String& pass) {
    prefs.begin(PREFS_NAMESPACE, false);
    prefs.putString("ssid", ssid);
    prefs.putString("pass", pass);
    prefs.end();
    savedSsid = ssid;
    savedPass = pass;
}

static void saveVolumePref() {
    prefs.begin(PREFS_NAMESPACE, false);
    prefs.putInt("vol", volume);
    prefs.end();
}

static void saveStationPref() {
    prefs.begin(PREFS_NAMESPACE, false);
    prefs.putInt("stn", currentStationIdx);
    prefs.end();
}

static void saveEqPrefs() {
    if (!audioOut) return;
    prefs.begin(PREFS_NAMESPACE, false);
    prefs.putUChar("eq_pre", audioOut->eq().getPresetIndex());
    for (int i = 0; i < EQ_BANDS; i++) {
        String key = "eq_b" + String(i);
        prefs.putChar(key.c_str(), audioOut->eq().getBandGain(i));
    }
    prefs.end();
}

static void showToast(const String& msg, uint32_t durationMs = 1800) {
    toastMsg = msg;
    toastUntil = millis() + durationMs;
    uiDirty = true;
}

static bool saveFavoriteStation(const RadioStation& st) {
    for (const auto& existing : stations) {
        if (existing.url == st.url) {
            showToast("Already saved!");
            return false;
        }
    }

    prefs.begin(PREFS_NAMESPACE, false);
    int count = prefs.getInt("fav_n", 0);
    if (count >= MAX_FAVORITES) {
        prefs.end();
        showToast("Favorites full (16)");
        return false;
    }

    String idx = String(count);
    prefs.putString(("fn" + idx).c_str(), st.name);
    prefs.putString(("fg" + idx).c_str(), st.genre);
    prefs.putString(("fu" + idx).c_str(), st.url);
    prefs.putInt("fav_n", count + 1);
    prefs.end();

    stations.push_back(st);
    showToast("Saved to List!");
    return true;
}

static void loadFavoriteStations() {
    prefs.begin(PREFS_NAMESPACE, true);
    int count = prefs.getInt("fav_n", 0);
    if (count < 0) count = 0;
    if (count > MAX_FAVORITES) count = MAX_FAVORITES;
    for (int i = 0; i < count; i++) {
        String idx = String(i);
        RadioStation st;
        st.name = prefs.getString(("fn" + idx).c_str(), "");
        st.genre = prefs.getString(("fg" + idx).c_str(), "Fav");
        st.url = prefs.getString(("fu" + idx).c_str(), "");
        if (st.name.length() > 0 && st.url.startsWith("http")) {
            stations.push_back(st);
        }
    }
    prefs.end();
}

// ============================================================================
// Stations (Built-in + Favorites + Optional SD Card /stations.txt)
// ============================================================================

static void loadStations() {
    stations.clear();

    SPI.begin(SD_SPI_SCK_PIN, SD_SPI_MISO_PIN, SD_SPI_MOSI_PIN, SD_SPI_CS_PIN);
    if (SD.begin(SD_SPI_CS_PIN, SPI, 20000000)) {
        if (SD.exists("/stations.txt")) {
            File f = SD.open("/stations.txt", FILE_READ);
            if (f) {
                while (f.available()) {
                    String line = f.readStringUntil('\n');
                    line.trim();
                    if (line.length() == 0 || line.startsWith("#")) continue;

                    int p1 = line.indexOf('|');
                    if (p1 < 0) continue;
                    int p2 = line.indexOf('|', p1 + 1);

                    RadioStation st;
                    if (p2 > p1) {
                        st.name = line.substring(0, p1);
                        st.genre = line.substring(p1 + 1, p2);
                        st.url = line.substring(p2 + 1);
                    } else {
                        st.name = line.substring(0, p1);
                        st.genre = "SD Card";
                        st.url = line.substring(p1 + 1);
                    }
                    st.name.trim();
                    st.genre.trim();
                    st.url.trim();
                    if (st.name.length() > 0 && st.url.startsWith("http")) {
                        stations.push_back(st);
                    }
                }
                f.close();
                if (!stations.empty()) {
                    sdLoaded = true;
                }
            }
        }
    }

    loadFavoriteStations();

    for (size_t i = 0; i < BUILTIN_STATION_COUNT; i++) {
        stations.push_back(BUILTIN_STATIONS[i]);
    }

    if (currentStationIdx < 0 || currentStationIdx >= (int)stations.size()) {
        currentStationIdx = 0;
    }
    stationCursor = currentStationIdx;
}

// ============================================================================
// Online Radio Search (Radio Browser API — no API key needed)
// ============================================================================

static String urlEncode(const String& str) {
    String encoded = "";
    for (size_t i = 0; i < str.length(); i++) {
        char c = str.charAt(i);
        if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded += c;
        } else if (c == ' ') {
            encoded += "%20";
        } else {
            char buf[4];
            snprintf(buf, sizeof(buf), "%%%02X", (unsigned char)c);
            encoded += buf;
        }
    }
    return encoded;
}

static void performStationSearch(const String& rawQuery) {
    searchResults.clear();
    searchCursor = 0;
    searchScroll = 0;
    searchStatusMsg = "";

    if (WiFi.status() != WL_CONNECTED) {
        searchStatusMsg = "No WiFi! Press [W] first";
        return;
    }

    isSearching = true;
    String q = rawQuery;
    q.trim();

    String url = "http://de1.api.radio-browser.info/json/stations/search?";
    url += "codec=MP3&is_https=false&hidebroken=true&order=clickcount&reverse=true&limit=15";

    if (q.length() == 2 && isalpha(q[0]) && isalpha(q[1])) {
        String cc = q;
        cc.toUpperCase();
        url += "&countrycode=" + cc;
    } else if (q.length() > 0) {
        url += "&name=" + urlEncode(q);
    }

    // Free heap cleanly by pausing the audio task while parsing JSON
    requestStopStreamSync(500);

    HTTPClient http;
    http.setTimeout(8000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (!http.begin(url)) {
        searchStatusMsg = "HTTP begin failed";
        isSearching = false;
        return;
    }
    http.addHeader("User-Agent", "ESP-FM/1.0 (M5Cardputer-Adv)");

    int httpCode = http.GET();
    if (httpCode != HTTP_CODE_OK) {
        searchStatusMsg = "API error (" + String(httpCode) + ")";
        http.end();
        isSearching = false;
        return;
    }

    JsonDocument filter;
    filter[0]["name"] = true;
    filter[0]["url_resolved"] = true;
    filter[0]["countrycode"] = true;
    filter[0]["bitrate"] = true;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
    http.end();

    if (err) {
        searchStatusMsg = "Parse error";
        isSearching = false;
        return;
    }

    JsonArray arr = doc.as<JsonArray>();
    for (JsonObject obj : arr) {
        String name = obj["name"] | "";
        String streamUrl = obj["url_resolved"] | "";
        String cc = obj["countrycode"] | "";
        int br = obj["bitrate"] | 0;

        name.trim();
        streamUrl.trim();
        if (name.length() == 0 || !streamUrl.startsWith("http://")) continue;

        RadioStation st;
        st.name = name;
        st.url = streamUrl;
        if (cc.length() > 0 && br > 0) {
            st.genre = cc + " " + String(br) + "k";
        } else if (cc.length() > 0) {
            st.genre = cc;
        } else if (br > 0) {
            st.genre = String(br) + "k";
        } else {
            st.genre = "Web";
        }
        searchResults.push_back(st);
    }

    if (searchResults.empty()) {
        searchStatusMsg = "No stations found";
    }
    isSearching = false;
    uiDirty = true;
}

// ============================================================================
// Playback & WiFi Control (non-blocking from UI Core 1)
// ============================================================================

static void playStationIdx(int idx) {
    if (stations.empty()) return;
    if (idx < 0) idx = (int)stations.size() - 1;
    if (idx >= (int)stations.size()) idx = 0;

    currentStationIdx = idx;
    stationCursor = idx;
    saveStationPref();

    const RadioStation& st = stations[currentStationIdx];
    String tuningMsg = "Tuning " + st.name + "...";
    setStatus(STATE_CONNECTING, &tuningMsg, nullptr);
    sendAudioCmd(CMD_PLAY, st.url, st.name);
    uiDirty = true;
}

static void applyVolume() {
    M5Cardputer.Speaker.setVolume(isMuted ? 0 : (uint8_t)volume);
    uiDirty = true;
}

static void connectSavedWifi() {
    if (savedSsid.length() == 0) {
        String msg = "Press [W] to setup WiFi";
        setStatus(STATE_NO_WIFI, &msg, nullptr);
        uiDirty = true;
        return;
    }

    sendAudioCmd(CMD_STOP);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false); // Disable modem sleep for much smoother radio streaming
    WiFi.disconnect(false);
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());

    String msg = "WiFi: " + savedSsid;
    setStatus(STATE_WIFI_CONNECTING, &msg, nullptr);
    wifiConnectStart = millis();
    uiDirty = true;
}

static void startWifiScan() {
    requestStopStreamSync(400);
    wifiScanning = true;
    wifiList.clear();
    wifiCursor = 0;
    wifiScroll = 0;

    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    int n = WiFi.scanNetworks(false, false);
    for (int i = 0; i < n; i++) {
        String s = WiFi.SSID(i);
        if (s.length() == 0) continue;
        bool found = false;
        for (auto& existing : wifiList) {
            if (existing.ssid == s) {
                if (WiFi.RSSI(i) > existing.rssi) existing.rssi = WiFi.RSSI(i);
                found = true;
                break;
            }
        }
        if (!found) {
            WifiEntry e;
            e.ssid = s;
            e.rssi = WiFi.RSSI(i);
            e.locked = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
            wifiList.push_back(e);
        }
    }
    WiFi.scanDelete();
    wifiScanning = false;
    uiDirty = true;
}

// ============================================================================
// Drawing Helpers
// ============================================================================

static void drawWifiIcon(int x, int y, bool connected, int32_t rssi) {
    uint16_t c = COL_DIM;
    int bars = 0;
    if (connected) {
        if (rssi > -58) { bars = 3; c = COL_GOOD; }
        else if (rssi > -72) { bars = 2; c = COL_ACCENT; }
        else { bars = 1; c = COL_WARN; }
    }
    canvas.fillRect(x,     y + 6, 3, 3, bars >= 1 ? c : COL_DIM);
    canvas.fillRect(x + 4, y + 3, 3, 6, bars >= 2 ? c : COL_DIM);
    canvas.fillRect(x + 8, y,     3, 9, bars >= 3 ? c : COL_DIM);
}

static void drawTopBar() {
    canvas.fillRect(0, 0, SCREEN_W, 18, COL_PANEL);
    canvas.drawFastHLine(0, 18, SCREEN_W, COL_DIM);

    canvas.fillRoundRect(3, 2, 46, 14, 3, COL_ACCENT);
    canvas.setTextColor(COL_BG, COL_ACCENT);
    canvas.setTextSize(1);
    canvas.setCursor(7, 5);
    canvas.print(ESPFM_NAME);

    if (audioOut) {
        String pre = audioOut->eq().getPresetName();
        int pw = pre.length() * 6 + 8;
        canvas.fillRoundRect(54, 2, pw, 14, 3, COL_PANEL_LIGHT);
        canvas.setTextColor(COL_ACCENT2, COL_PANEL_LIGHT);
        canvas.setCursor(58, 5);
        canvas.print(pre);
    }

    canvas.setTextColor(isMuted ? COL_ERR : COL_TEXT, COL_PANEL);
    canvas.setCursor(132, 5);
    if (isMuted) {
        canvas.print("MUTE");
    } else {
        int pct = (volume * 100) / MAX_VOLUME;
        canvas.printf("V:%d%%", pct);
    }

    bool connected = (WiFi.status() == WL_CONNECTED);
    drawWifiIcon(180, 4, connected, connected ? WiFi.RSSI() : -100);

    uint16_t batCol = lastBatteryPct > 25 ? COL_GOOD : COL_ERR;
    canvas.drawRect(198, 4, 22, 10, COL_MUTED);
    canvas.fillRect(220, 7, 2, 4, COL_MUTED);
    int fillW = (lastBatteryPct * 18) / 100;
    if (fillW < 1) fillW = 1;
    canvas.fillRect(200, 6, fillW, 6, batCol);
}

static void drawBottomHint(const char* text) {
    canvas.fillRect(0, SCREEN_H - 13, SCREEN_W, 13, COL_PANEL);
    canvas.drawFastHLine(0, SCREEN_H - 13, SCREEN_W, COL_DIM);
    canvas.setTextColor(COL_MUTED, COL_PANEL);
    canvas.setTextSize(1);
    canvas.setCursor(4, SCREEN_H - 10);
    canvas.print(text);
}

static void drawPlayerScreen() {
    drawTopBar();

    StreamState stSnapshot;
    String titleSnapshot, brSnapshot;
    bool resetMq = false;
    getStatusSnapshot(stSnapshot, titleSnapshot, brSnapshot, resetMq);
    if (resetMq) marqueeOffset = 0;

    const char* badge = "READY";
    uint16_t badgeCol = COL_MUTED;
    switch (stSnapshot) {
        case STATE_NO_WIFI:         badge = "NO WIFI";   badgeCol = COL_ERR; break;
        case STATE_WIFI_CONNECTING: badge = "WIFI...";   badgeCol = COL_WARN; break;
        case STATE_CONNECTING:      badge = "TUNING";    badgeCol = COL_WARN; break;
        case STATE_BUFFERING:       badge = "BUFFER";    badgeCol = COL_ACCENT2; break;
        case STATE_PLAYING:         badge = "ON AIR";    badgeCol = COL_GOOD; break;
        case STATE_PAUSED:          badge = "PAUSED";    badgeCol = COL_MUTED; break;
        case STATE_ERROR:           badge = "ERROR";     badgeCol = COL_ERR; break;
    }

    canvas.fillRoundRect(6, 24, 52, 13, 3, badgeCol);
    canvas.setTextColor(COL_BG, badgeCol);
    canvas.setTextSize(1);
    canvas.setCursor(11, 27);
    canvas.print(badge);

    canvas.setTextColor(COL_MUTED, COL_BG);
    canvas.setCursor(64, 27);
    if (!stations.empty()) {
        const RadioStation& st = stations[currentStationIdx];
        canvas.printf("%02d/%02d  %s", currentStationIdx + 1, (int)stations.size(), st.genre.c_str());
        if (brSnapshot.length() > 0) {
            canvas.setCursor(SCREEN_W - (brSnapshot.length() * 6) - 6, 27);
            canvas.setTextColor(COL_ACCENT, COL_BG);
            canvas.print(brSnapshot);
        }

        canvas.setTextColor(COL_TEXT, COL_BG);
        canvas.setTextSize(2);
        canvas.setCursor(6, 42);
        String name = st.name;
        if (name.length() > 19) name = name.substring(0, 18) + ".";
        canvas.print(name);
    }

    canvas.setTextSize(1);
    canvas.fillRect(4, 62, SCREEN_W - 8, 12, COL_BG);
    canvas.setTextColor(COL_ACCENT, COL_BG);
    int maxChars = 37;
    if ((int)titleSnapshot.length() <= maxChars) {
        canvas.setCursor(6, 64);
        canvas.print(titleSnapshot);
    } else {
        String padded = titleSnapshot + "   *   " + titleSnapshot;
        if (millis() - lastMarqueeTick > 220) {
            lastMarqueeTick = millis();
            marqueeOffset++;
            if (marqueeOffset >= (int)titleSnapshot.length() + 7) marqueeOffset = 0;
        }
        canvas.setCursor(6, 64);
        canvas.print(padded.substring(marqueeOffset, marqueeOffset + maxChars));
    }

    canvas.fillRoundRect(5, 78, SCREEN_W - 10, 41, 4, COL_PANEL);
    canvas.drawRoundRect(5, 78, SCREEN_W - 10, 41, 4, COL_DIM);

    uint8_t levels[VIZ_BARS] = {0};
    if (audioOut && stSnapshot == STATE_PLAYING && !isMuted) {
        audioOut->getVizLevels(levels);
    }

    if (millis() - lastVizPeakDrop > 90) {
        lastVizPeakDrop = millis();
        for (int i = 0; i < VIZ_BARS; i++) {
            if (vizPeaks[i] > 3) vizPeaks[i] -= 3;
            else vizPeaks[i] = 0;
        }
    }

    const int barAreaX = 10;
    const int barAreaBottom = 115;
    const int maxBarH = 32;
    const int barW = 10;
    const int barGap = 4;

    for (int i = 0; i < VIZ_BARS; i++) {
        uint8_t lvl = levels[i];
        if (lvl > vizPeaks[i]) vizPeaks[i] = lvl;

        int h = (lvl * maxBarH) / 100;
        int ph = (vizPeaks[i] * maxBarH) / 100;
        int x = barAreaX + i * (barW + barGap);

        canvas.fillRect(x, barAreaBottom - maxBarH, barW, maxBarH, COL_PANEL_LIGHT);

        for (int s = 0; s < h; s += 3) {
            uint16_t col = COL_GOOD;
            if (s > 22) col = COL_ERR;
            else if (s > 14) col = COL_ACCENT2;
            else if (s > 7) col = COL_ACCENT;
            canvas.fillRect(x, barAreaBottom - s - 2, barW, 2, col);
        }

        if (ph > 1) {
            canvas.fillRect(x, barAreaBottom - ph, barW, 2, COL_TEXT);
        }
    }

    drawBottomHint("[,/.]Stn [S]Search [L]List [E]EQ [W]WiFi");
}

static void drawStationsScreen() {
    drawTopBar();

    canvas.setTextColor(COL_ACCENT, COL_BG);
    canvas.setTextSize(1);
    canvas.setCursor(6, 22);
    canvas.printf("STATIONS (%d)%s", (int)stations.size(), sdLoaded ? "  [SD+]" : "");

    const int visibleRows = 5;
    if (stationCursor < stationScroll) stationScroll = stationCursor;
    if (stationCursor >= stationScroll + visibleRows) stationScroll = stationCursor - visibleRows + 1;

    for (int r = 0; r < visibleRows; r++) {
        int idx = stationScroll + r;
        if (idx >= (int)stations.size()) break;

        int y = 34 + r * 17;
        bool selected = (idx == stationCursor);
        bool playing = (idx == currentStationIdx);

        if (selected) {
            canvas.fillRoundRect(4, y, SCREEN_W - 8, 15, 3, COL_PANEL_LIGHT);
            canvas.drawRoundRect(4, y, SCREEN_W - 8, 15, 3, COL_ACCENT);
        }

        canvas.setCursor(8, y + 4);
        canvas.setTextColor(playing ? COL_GOOD : (selected ? COL_ACCENT : COL_MUTED));
        canvas.print(playing ? ">" : " ");
        canvas.printf("%02d ", idx + 1);

        canvas.setTextColor(selected ? COL_TEXT : COL_MUTED);
        String n = stations[idx].name;
        if (n.length() > 19) n = n.substring(0, 18) + ".";
        canvas.print(n);

        String g = stations[idx].genre;
        if (g.length() > 9) g = g.substring(0, 9);
        canvas.setTextColor(COL_ACCENT2);
        canvas.setCursor(SCREEN_W - (g.length() * 6) - 8, y + 4);
        canvas.print(g);
    }

    drawBottomHint("[;/./Up/Dn]Move [Enter]Play [Esc]Back");
}

static void drawSearchInputScreen() {
    drawTopBar();

    canvas.setTextSize(1);
    canvas.setTextColor(COL_ACCENT, COL_BG);
    canvas.setCursor(8, 26);
    canvas.print("SEARCH ONLINE RADIO");

    canvas.setTextColor(COL_MUTED, COL_BG);
    canvas.setCursor(8, 40);
    canvas.print("Type name, genre, or country (ex: ID)");

    canvas.fillRoundRect(6, 56, SCREEN_W - 12, 24, 4, COL_PANEL);
    canvas.drawRoundRect(6, 56, SCREEN_W - 12, 24, 4, COL_ACCENT);

    canvas.setTextColor(COL_TEXT, COL_PANEL);
    canvas.setCursor(12, 64);
    String shown = searchQuery;
    if (shown.length() > 33) shown = shown.substring(shown.length() - 33);
    canvas.print(shown);
    if ((millis() / 400) % 2 == 0) {
        canvas.print("_");
    }

    canvas.setTextColor(COL_ACCENT2, COL_BG);
    canvas.setCursor(8, 89);
    canvas.print("Tips: empty = Top Global, ID = Indonesia");
    canvas.setTextColor(COL_MUTED, COL_BG);
    canvas.setCursor(8, 102);
    canvas.print("Source: Radio Browser API (MP3 HTTP)");

    drawBottomHint("[Type]Query [Del]Erase [Enter]Search");
}

static void drawSearchResultsScreen() {
    drawTopBar();

    canvas.setTextSize(1);
    canvas.setTextColor(COL_ACCENT, COL_BG);
    canvas.setCursor(6, 22);
    canvas.printf("RESULTS (%d)", (int)searchResults.size());
    canvas.setTextColor(COL_MUTED, COL_BG);
    canvas.setCursor(166, 22);
    canvas.print("[S] New");

    if (isSearching) {
        canvas.setTextColor(COL_ACCENT2, COL_BG);
        canvas.setCursor(44, 62);
        canvas.print("Searching Radio Browser...");
    } else if (searchResults.empty()) {
        canvas.setTextColor(COL_WARN, COL_BG);
        canvas.setCursor(28, 62);
        canvas.print(searchStatusMsg.length() > 0 ? searchStatusMsg : "No stations found");
    } else {
        const int visibleRows = 5;
        if (searchCursor < searchScroll) searchScroll = searchCursor;
        if (searchCursor >= searchScroll + visibleRows) searchScroll = searchCursor - visibleRows + 1;

        for (int r = 0; r < visibleRows; r++) {
            int idx = searchScroll + r;
            if (idx >= (int)searchResults.size()) break;

            int y = 34 + r * 17;
            bool selected = (idx == searchCursor);

            if (selected) {
                canvas.fillRoundRect(4, y, SCREEN_W - 8, 15, 3, COL_PANEL_LIGHT);
                canvas.drawRoundRect(4, y, SCREEN_W - 8, 15, 3, COL_ACCENT);
            }

            canvas.setCursor(8, y + 4);
            canvas.setTextColor(selected ? COL_TEXT : COL_MUTED);
            String n = searchResults[idx].name;
            if (n.length() > 21) n = n.substring(0, 20) + ".";
            canvas.print(n);

            String g = searchResults[idx].genre;
            if (g.length() > 9) g = g.substring(0, 9);
            canvas.setTextColor(COL_ACCENT2);
            canvas.setCursor(SCREEN_W - (g.length() * 6) - 8, y + 4);
            canvas.print(g);
        }
    }

    drawBottomHint("[Enter]Play [F]Save [S]Search [Esc]Back");
}

static void drawEqScreen() {
    drawTopBar();

    canvas.setTextSize(1);
    canvas.setTextColor(COL_ACCENT, COL_BG);
    canvas.setCursor(6, 22);
    canvas.print("EQUALIZER  ");
    if (audioOut) {
        canvas.setTextColor(COL_ACCENT2, COL_BG);
        canvas.printf("[%s]", audioOut->eq().getPresetName());
    }
    canvas.setTextColor(COL_MUTED, COL_BG);
    canvas.setCursor(164, 22);
    canvas.print("[P] Preset");

    canvas.fillRoundRect(6, 33, SCREEN_W - 12, 84, 4, COL_PANEL);
    canvas.drawRoundRect(6, 33, SCREEN_W - 12, 84, 4, COL_DIM);

    const int midY = 72;
    const int halfH = 27;
    canvas.drawFastHLine(14, midY, SCREEN_W - 28, COL_DIM);
    canvas.setTextColor(COL_MUTED, COL_PANEL);
    canvas.setCursor(10, midY - halfH - 2);
    canvas.print("+");
    canvas.setCursor(10, midY + halfH - 5);
    canvas.print("-");

    const int startX = 28;
    const int spacing = 40;

    for (int i = 0; i < EQ_BANDS; i++) {
        int8_t g = audioOut ? audioOut->eq().getBandGain(i) : 0;
        bool sel = (i == eqSelectedBand);
        int cx = startX + i * spacing;

        canvas.fillRect(cx + 9, midY - halfH, 4, halfH * 2, COL_BG);

        int barH = (abs(g) * halfH) / 12;
        if (barH > 0) {
            uint16_t col = (g > 0) ? (sel ? COL_ACCENT : COL_GOOD) : (sel ? COL_ACCENT2 : COL_WARN);
            if (g > 0) {
                canvas.fillRect(cx + 7, midY - barH, 8, barH, col);
            } else {
                canvas.fillRect(cx + 7, midY, 8, barH, col);
            }
        }

        int knobY = midY - (g * halfH) / 12;
        canvas.fillRoundRect(cx + 3, knobY - 3, 16, 6, 2, sel ? COL_TEXT : COL_MUTED);

        if (sel) {
            canvas.drawRoundRect(cx - 2, 37, 26, 76, 3, COL_ACCENT);
        }

        canvas.setTextColor(sel ? COL_TEXT : COL_MUTED, COL_PANEL);
        canvas.setCursor(cx + (g >= 10 || g <= -10 ? 0 : 3), 39);
        canvas.printf("%+d", g);

        canvas.setTextColor(sel ? COL_ACCENT : COL_MUTED, COL_PANEL);
        int lw = strlen(EQ_LABELS[i]) * 6;
        canvas.setCursor(cx + 11 - lw / 2, 105);
        canvas.print(EQ_LABELS[i]);
    }

    drawBottomHint("[A/D]Band [W/S]Gain [P]Preset [Enter]Save");
}

static void drawWifiListScreen() {
    drawTopBar();

    canvas.setTextSize(1);
    canvas.setTextColor(COL_ACCENT, COL_BG);
    canvas.setCursor(6, 22);
    canvas.printf("WIFI SCAN (%d)", (int)wifiList.size());
    canvas.setTextColor(COL_MUTED, COL_BG);
    canvas.setCursor(166, 22);
    canvas.print("[R] Rescan");

    if (wifiList.empty()) {
        canvas.setTextColor(COL_WARN, COL_BG);
        canvas.setCursor(32, 62);
        canvas.print(wifiScanning ? "Scanning networks..." : "No 2.4GHz networks found");
    } else {
        const int visibleRows = 5;
        if (wifiCursor < wifiScroll) wifiScroll = wifiCursor;
        if (wifiCursor >= wifiScroll + visibleRows) wifiScroll = wifiCursor - visibleRows + 1;

        for (int r = 0; r < visibleRows; r++) {
            int idx = wifiScroll + r;
            if (idx >= (int)wifiList.size()) break;

            int y = 34 + r * 17;
            bool selected = (idx == wifiCursor);

            if (selected) {
                canvas.fillRoundRect(4, y, SCREEN_W - 8, 15, 3, COL_PANEL_LIGHT);
                canvas.drawRoundRect(4, y, SCREEN_W - 8, 15, 3, COL_ACCENT);
            }

            canvas.setCursor(8, y + 4);
            canvas.setTextColor(selected ? COL_TEXT : COL_MUTED);
            String s = wifiList[idx].ssid;
            if (s.length() > 26) s = s.substring(0, 25) + ".";
            canvas.print(s);

            if (wifiList[idx].locked) {
                canvas.setTextColor(COL_ACCENT2);
                canvas.setCursor(SCREEN_W - 42, y + 4);
                canvas.print("*");
            }

            drawWifiIcon(SCREEN_W - 22, y + 3, true, wifiList[idx].rssi);
        }
    }

    drawBottomHint("[;/./Up/Dn]Move [Enter]Select [Esc]Back");
}

static void drawWifiPassScreen() {
    drawTopBar();

    canvas.setTextSize(1);
    canvas.setTextColor(COL_ACCENT, COL_BG);
    canvas.setCursor(8, 26);
    canvas.print("CONNECT TO WIFI:");

    canvas.setTextColor(COL_TEXT, COL_BG);
    canvas.setTextSize(1);
    canvas.setCursor(8, 40);
    String s = wifiTargetSsid;
    if (s.length() > 35) s = s.substring(0, 34) + ".";
    canvas.print(s);

    canvas.setTextColor(COL_MUTED, COL_BG);
    canvas.setCursor(8, 60);
    canvas.print("Password:");

    canvas.fillRoundRect(6, 72, SCREEN_W - 12, 24, 4, COL_PANEL);
    canvas.drawRoundRect(6, 72, SCREEN_W - 12, 24, 4, COL_ACCENT);

    canvas.setTextColor(COL_TEXT, COL_PANEL);
    canvas.setCursor(12, 80);
    String shown = wifiInputPass;
    if (shown.length() > 33) shown = shown.substring(shown.length() - 33);
    canvas.print(shown);
    if ((millis() / 400) % 2 == 0) {
        canvas.print("_");
    }

    canvas.setTextColor(COL_MUTED, COL_BG);
    canvas.setCursor(8, 102);
    canvas.print("Leave empty for open network");

    drawBottomHint("[Type]Password [Del]Erase [Enter]Connect");
}

static void drawToast() {
    if (millis() >= toastUntil || toastMsg.length() == 0) return;
    int tw = toastMsg.length() * 6 + 16;
    int tx = (SCREEN_W - tw) / 2;
    int ty = 48;
    canvas.fillRoundRect(tx, ty, tw, 22, 4, COL_GOOD);
    canvas.drawRoundRect(tx, ty, tw, 22, 4, COL_TEXT);
    canvas.setTextColor(COL_BG, COL_GOOD);
    canvas.setTextSize(1);
    canvas.setCursor(tx + 8, ty + 7);
    canvas.print(toastMsg);
}

static void renderUi() {
    canvas.fillSprite(COL_BG);
    switch (currentScreen) {
        case SCREEN_PLAYER:         drawPlayerScreen(); break;
        case SCREEN_STATIONS:       drawStationsScreen(); break;
        case SCREEN_SEARCH_INPUT:   drawSearchInputScreen(); break;
        case SCREEN_SEARCH_RESULTS: drawSearchResultsScreen(); break;
        case SCREEN_EQ:             drawEqScreen(); break;
        case SCREEN_WIFI_LIST:      drawWifiListScreen(); break;
        case SCREEN_WIFI_PASS:      drawWifiPassScreen(); break;
    }
    drawToast();
    canvas.pushSprite(0, 0);
}

// ============================================================================
// Keyboard Handling (Core 1 — instant, never blocked by streaming!)
// ============================================================================

static void handlePlayerKey(const Keyboard_Class::KeysState& ks, char c) {
    char lc = tolower(c);

    if (c == ',' || lc == 'a') {
        playStationIdx(currentStationIdx - 1);
    } else if (c == '/' || lc == 'd') {
        playStationIdx(currentStationIdx + 1);
    } else if (c == ';' || lc == '+') {
        isMuted = false;
        volume = min(MAX_VOLUME, volume + VOLUME_STEP);
        applyVolume();
        saveVolumePref();
    } else if (c == '.' || lc == '-') {
        isMuted = false;
        volume = max(0, volume - VOLUME_STEP);
        applyVolume();
        saveVolumePref();
    } else if (lc == 'm') {
        isMuted = !isMuted;
        applyVolume();
    } else if (c == ' ') {
        if (streamState == STATE_PLAYING || streamState == STATE_BUFFERING || streamState == STATE_CONNECTING) {
            sendAudioCmd(CMD_STOP);
            String msg = "Paused - [Space] Resume";
            setStatus(STATE_PAUSED, &msg, nullptr);
        } else {
            playStationIdx(currentStationIdx);
        }
    } else if (lc == 'r') {
        playStationIdx(currentStationIdx);
    } else if (lc == 'l') {
        stationCursor = currentStationIdx;
        currentScreen = SCREEN_STATIONS;
    } else if (lc == 's') {
        currentScreen = SCREEN_SEARCH_INPUT;
    } else if (lc == 'e') {
        currentScreen = SCREEN_EQ;
    } else if (lc == 'w') {
        currentScreen = SCREEN_WIFI_LIST;
        wifiScanning = true;
        renderUi();
        startWifiScan();
    }
    if (ks.enter) {
        stationCursor = currentStationIdx;
        currentScreen = SCREEN_STATIONS;
    }
    uiDirty = true;
}

static void handleStationsKey(const Keyboard_Class::KeysState& ks, char c) {
    char lc = tolower(c);
    if (c == ';' || lc == 'w' || c == ',') {
        if (!stations.empty()) {
            stationCursor--;
            if (stationCursor < 0) stationCursor = (int)stations.size() - 1;
        }
    } else if (c == '.' || lc == 's' || c == '/') {
        if (!stations.empty()) {
            stationCursor++;
            if (stationCursor >= (int)stations.size()) stationCursor = 0;
        }
    } else if (lc == 'l' || c == '`' || c == 0x1b) {
        currentScreen = SCREEN_PLAYER;
    }
    if (ks.enter) {
        currentScreen = SCREEN_PLAYER;
        playStationIdx(stationCursor);
    }
    uiDirty = true;
}

static void handleSearchInputKey(const Keyboard_Class::KeysState& ks) {
    for (auto ch : ks.word) {
        if (ch == '`' || ch == 0x1b) {
            currentScreen = SCREEN_PLAYER;
            uiDirty = true;
            return;
        }
        if (ch >= 32 && ch <= 126 && searchQuery.length() < 32) {
            searchQuery += ch;
        }
    }
    if (ks.del && searchQuery.length() > 0) {
        searchQuery.remove(searchQuery.length() - 1);
    }
    if (ks.enter) {
        currentScreen = SCREEN_SEARCH_RESULTS;
        isSearching = true;
        renderUi();
        performStationSearch(searchQuery);
    }
    uiDirty = true;
}

static void handleSearchResultsKey(const Keyboard_Class::KeysState& ks, char c) {
    char lc = tolower(c);
    if (c == ';' || lc == 'w' || c == ',') {
        if (!searchResults.empty()) {
            searchCursor--;
            if (searchCursor < 0) searchCursor = (int)searchResults.size() - 1;
        }
    } else if (c == '.' || lc == '/') {
        if (!searchResults.empty()) {
            searchCursor++;
            if (searchCursor >= (int)searchResults.size()) searchCursor = 0;
        }
    } else if (lc == 's') {
        currentScreen = SCREEN_SEARCH_INPUT;
    } else if (lc == 'f' && !searchResults.empty()) {
        saveFavoriteStation(searchResults[searchCursor]);
    } else if (c == '`' || c == 0x1b) {
        currentScreen = SCREEN_PLAYER;
    }
    if (ks.enter && !searchResults.empty()) {
        RadioStation st = searchResults[searchCursor];
        int foundIdx = -1;
        for (size_t i = 0; i < stations.size(); i++) {
            if (stations[i].url == st.url) {
                foundIdx = (int)i;
                break;
            }
        }
        if (foundIdx < 0) {
            stations.push_back(st);
            foundIdx = (int)stations.size() - 1;
        }
        currentStationIdx = foundIdx;
        stationCursor = foundIdx;
        currentScreen = SCREEN_PLAYER;
        String tuningMsg = "Tuning " + st.name + "...";
        setStatus(STATE_CONNECTING, &tuningMsg, nullptr);
        sendAudioCmd(CMD_PLAY, st.url, st.name);
    }
    uiDirty = true;
}

static void handleEqKey(const Keyboard_Class::KeysState& ks, char c) {
    char lc = tolower(c);
    if (!audioOut) return;

    if (c == ',' || lc == 'a') {
        eqSelectedBand = (eqSelectedBand + EQ_BANDS - 1) % EQ_BANDS;
    } else if (c == '/' || lc == 'd') {
        eqSelectedBand = (eqSelectedBand + 1) % EQ_BANDS;
    } else if (c == ';' || lc == 'w' || c == '+') {
        audioOut->eq().setBandGain(eqSelectedBand, audioOut->eq().getBandGain(eqSelectedBand) + 1);
    } else if (c == '.' || lc == 's' || c == '-') {
        audioOut->eq().setBandGain(eqSelectedBand, audioOut->eq().getBandGain(eqSelectedBand) - 1);
    } else if (lc == 'p') {
        uint8_t next = (audioOut->eq().getPresetIndex() + 1) % EQ_PRESET_CUSTOM;
        audioOut->eq().applyPreset(next);
    } else if (lc == '0') {
        audioOut->eq().applyPreset(0);
    } else if (lc == 'e' || c == '`' || c == 0x1b) {
        saveEqPrefs();
        currentScreen = SCREEN_PLAYER;
    }
    if (ks.enter) {
        saveEqPrefs();
        currentScreen = SCREEN_PLAYER;
    }
    uiDirty = true;
}

static void handleWifiListKey(const Keyboard_Class::KeysState& ks, char c) {
    char lc = tolower(c);
    if (c == ';' || lc == 'w' || c == ',') {
        if (!wifiList.empty()) {
            wifiCursor--;
            if (wifiCursor < 0) wifiCursor = (int)wifiList.size() - 1;
        }
    } else if (c == '.' || lc == 's' || c == '/') {
        if (!wifiList.empty()) {
            wifiCursor++;
            if (wifiCursor >= (int)wifiList.size()) wifiCursor = 0;
        }
    } else if (lc == 'r') {
        wifiScanning = true;
        renderUi();
        startWifiScan();
    } else if (c == '`' || c == 0x1b) {
        currentScreen = SCREEN_PLAYER;
    }
    if (ks.enter && !wifiList.empty()) {
        wifiTargetSsid = wifiList[wifiCursor].ssid;
        if (!wifiList[wifiCursor].locked) {
            saveWifiPrefs(wifiTargetSsid, "");
            currentScreen = SCREEN_PLAYER;
            connectSavedWifi();
        } else {
            wifiInputPass = (wifiTargetSsid == savedSsid) ? savedPass : "";
            currentScreen = SCREEN_WIFI_PASS;
        }
    }
    uiDirty = true;
}

static void handleWifiPassKey(const Keyboard_Class::KeysState& ks) {
    for (auto ch : ks.word) {
        if (ch == '`' || ch == 0x1b) {
            currentScreen = SCREEN_WIFI_LIST;
            uiDirty = true;
            return;
        }
        if (ch >= 32 && ch <= 126 && wifiInputPass.length() < 63) {
            wifiInputPass += ch;
        }
    }
    if (ks.del && wifiInputPass.length() > 0) {
        wifiInputPass.remove(wifiInputPass.length() - 1);
    }
    if (ks.enter) {
        saveWifiPrefs(wifiTargetSsid, wifiInputPass);
        currentScreen = SCREEN_PLAYER;
        connectSavedWifi();
    }
    uiDirty = true;
}

static void handleKeyboard() {
    if (!M5Cardputer.Keyboard.isChange()) return;
    if (!M5Cardputer.Keyboard.isPressed()) return;

    auto ks = M5Cardputer.Keyboard.keysState();

    if (currentScreen == SCREEN_WIFI_PASS) {
        handleWifiPassKey(ks);
        return;
    }
    if (currentScreen == SCREEN_SEARCH_INPUT) {
        handleSearchInputKey(ks);
        return;
    }

    if (ks.word.empty() && ks.enter) {
        switch (currentScreen) {
            case SCREEN_PLAYER:         handlePlayerKey(ks, 0); break;
            case SCREEN_STATIONS:       handleStationsKey(ks, 0); break;
            case SCREEN_SEARCH_RESULTS: handleSearchResultsKey(ks, 0); break;
            case SCREEN_EQ:             handleEqKey(ks, 0); break;
            case SCREEN_WIFI_LIST:      handleWifiListKey(ks, 0); break;
            default: break;
        }
        return;
    }

    for (auto ch : ks.word) {
        switch (currentScreen) {
            case SCREEN_PLAYER:         handlePlayerKey(ks, ch); break;
            case SCREEN_STATIONS:       handleStationsKey(ks, ch); break;
            case SCREEN_SEARCH_RESULTS: handleSearchResultsKey(ks, ch); break;
            case SCREEN_EQ:             handleEqKey(ks, ch); break;
            case SCREEN_WIFI_LIST:      handleWifiListKey(ks, ch); break;
            default: break;
        }
    }
}

// ============================================================================
// Setup & Loop (Core 1: silky-smooth UI & instant keyboard!)
// ============================================================================

void setup() {
    stateMutex = xSemaphoreCreateMutex();

    auto cfg = M5.config();
    M5Cardputer.begin(cfg, true);

    M5Cardputer.Display.setRotation(1);
    M5Cardputer.Display.setBrightness(110);
    canvas.createSprite(SCREEN_W, SCREEN_H);
    canvas.setTextWrap(false);

    // Boot splash
    canvas.fillSprite(COL_BG);
    canvas.setTextColor(COL_ACCENT);
    canvas.setTextSize(3);
    canvas.setCursor(48, 38);
    canvas.print("ESP-FM");
    canvas.setTextColor(COL_MUTED);
    canvas.setTextSize(1);
    canvas.setCursor(52, 74);
    canvas.print("Cardputer-Adv Web Radio");
    canvas.setTextColor(COL_ACCENT2);
    canvas.setCursor(74, 90);
    canvas.printf("v%s Dual-Core + EQ", ESPFM_VERSION);
    canvas.pushSprite(0, 0);

    // Initialize ES8311 speaker via M5Unified (higher task priority for glitch-free audio)
    auto spkCfg = M5Cardputer.Speaker.config();
    spkCfg.sample_rate = 44100;
    spkCfg.stereo = true;
    spkCfg.dma_buf_count = 10;
    spkCfg.dma_buf_len = 256;
    spkCfg.task_priority = 3;
    M5Cardputer.Speaker.config(spkCfg);
    M5Cardputer.Speaker.begin();

    audioOut = new AudioOutputM5SpeakerEQ(&M5Cardputer.Speaker, 0);

    loadPreferences();
    applyVolume();
    loadStations();

    // Launch dedicated audio streaming/decoding task on Core 0
    xTaskCreatePinnedToCore(
        audioTask,
        "espfm_audio",
        10240,
        nullptr,
        1,
        &audioTaskHandle,
        0
    );

    delay(500);
    lastBatteryPct = M5Cardputer.Power.getBatteryLevel();
    connectSavedWifi();
}

void loop() {
    M5Cardputer.update();
    handleKeyboard();

    uint32_t now = millis();

    // WiFi connection state check (non-blocking)
    if (streamState == STATE_WIFI_CONNECTING) {
        if (WiFi.status() == WL_CONNECTED) {
            playStationIdx(currentStationIdx);
        } else if (now - wifiConnectStart > 15000) {
            String msg = "WiFi failed - [W] Setup";
            setStatus(STATE_NO_WIFI, &msg, nullptr);
            uiDirty = true;
        }
    }

    // Periodic battery read
    if (now - lastBatteryCheck > 5000) {
        lastBatteryCheck = now;
        lastBatteryPct = M5Cardputer.Power.getBatteryLevel();
        uiDirty = true;
    }

    // Smart UI refresh: instant on keypress, ~15 FPS on Player visualizer, blink only on text inputs
    bool needDraw = uiDirty;
    if (currentScreen == SCREEN_PLAYER && (now - lastUiDraw >= 66)) {
        needDraw = true;
    } else if ((currentScreen == SCREEN_SEARCH_INPUT || currentScreen == SCREEN_WIFI_PASS) && (now - lastCursorBlink >= 400)) {
        lastCursorBlink = now;
        needDraw = true;
    } else if (toastMsg.length() > 0 && now >= toastUntil) {
        toastMsg = "";
        needDraw = true;
    }

    if (needDraw) {
        uiDirty = false;
        lastUiDraw = now;
        renderUi();
    }

    // Short sleep keeps Core 1 responsive while saving power & CPU bus time
    delay(4);
}
