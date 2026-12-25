#include <Arduino.h>
#include <M5Cardputer.h>
#include <WiFi.h>
#include <SPI.h>
#include <SD.h>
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

struct WifiEntry {
    String ssid;
    int32_t rssi;
    bool locked;
};

static M5Canvas canvas(&M5Cardputer.Display);
static Preferences prefs;

// Audio pipeline
static AudioOutputM5SpeakerEQ* audioOut = nullptr;
static AudioFileSourceICYStream* audioFile = nullptr;
static AudioFileSourceBuffer* audioBuff = nullptr;
static AudioGeneratorMP3* mp3 = nullptr;

// Stations
static std::vector<RadioStation> stations;
static int currentStationIdx = 0;
static int stationCursor = 0;
static int stationScroll = 0;
static bool sdLoaded = false;

// UI & playback state
static AppScreen currentScreen = SCREEN_PLAYER;
static StreamState streamState = STATE_NO_WIFI;
static String streamTitle = "Ready";
static String streamBitrate = "";
static String errorMsg = "";

static int volume = DEFAULT_VOLUME;
static bool isMuted = false;
static uint8_t eqSelectedBand = 0;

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

// Reconnect & timers
static uint32_t lastUiDraw = 0;
static uint32_t lastReconnectAttempt = 0;
static uint32_t streamStartTime = 0;
static bool pendingStreamStart = false;
static uint32_t pendingStreamAt = 0;
static int lastBatteryPct = 100;
static uint32_t lastBatteryCheck = 0;

// ============================================================================
// Audio Callbacks
// ============================================================================

static void mdCallback(void* cbData, const char* type, bool isUnicode, const char* str) {
    (void)cbData;
    (void)isUnicode;
    if (!type || !str) return;

    if (strcmp(type, "StreamTitle") == 0) {
        String s(str);
        s.trim();
        if (s.length() > 0) {
            streamTitle = s;
            marqueeOffset = 0;
        }
    } else if (strcmp(type, "icy-br") == 0) {
        String br(str);
        br.trim();
        if (br.length() > 0) {
            streamBitrate = br + "k";
        }
    }
}

static void statusCallback(void* cbData, int code, const char* str) {
    (void)cbData;
    if (code == 257) {
        streamState = STATE_BUFFERING;
    } else if (code == 2) {
        streamState = STATE_ERROR;
        if (str) errorMsg = String(str);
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

// ============================================================================
// Stations (Built-in + Optional SD Card /stations.txt)
// ============================================================================

static void loadStations() {
    stations.clear();

    // Try loading custom stations from MicroSD (/stations.txt: Name|URL or Name|Genre|URL)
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

    // Append built-in stations (always available even without SD card)
    for (size_t i = 0; i < BUILTIN_STATION_COUNT; i++) {
        stations.push_back(BUILTIN_STATIONS[i]);
    }

    if (currentStationIdx < 0 || currentStationIdx >= (int)stations.size()) {
        currentStationIdx = 0;
    }
    stationCursor = currentStationIdx;
}

// ============================================================================
// Audio Stream Control
// ============================================================================

static void stopStream() {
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

static void startStream(int idx) {
    if (stations.empty()) return;
    if (idx < 0) idx = (int)stations.size() - 1;
    if (idx >= (int)stations.size()) idx = 0;

    currentStationIdx = idx;
    stationCursor = idx;
    saveStationPref();

    stopStream();
    streamBitrate = "";
    errorMsg = "";
    marqueeOffset = 0;

    if (WiFi.status() != WL_CONNECTED) {
        streamState = STATE_NO_WIFI;
        streamTitle = "Press [W] to setup WiFi";
        return;
    }

    const RadioStation& st = stations[currentStationIdx];
    streamState = STATE_CONNECTING;
    streamTitle = "Connecting...";
    streamStartTime = millis();

    audioFile = new AudioFileSourceICYStream(st.url.c_str());
    audioFile->RegisterMetadataCB(mdCallback, nullptr);
    audioFile->RegisterStatusCB(statusCallback, nullptr);

    audioBuff = new AudioFileSourceBuffer(audioFile, AUDIO_BUFFER_SIZE);

    mp3 = new AudioGeneratorMP3();
    mp3->RegisterStatusCB(statusCallback, nullptr);

    if (mp3->begin(audioBuff, audioOut)) {
        streamState = STATE_BUFFERING;
        streamTitle = st.name;
    } else {
        stopStream();
        streamState = STATE_ERROR;
        errorMsg = "Stream open failed";
        streamTitle = "Tap [R] to retry";
    }
}

static void scheduleStreamStart(int idx, uint32_t delayMs = 200) {
    stopStream();
    currentStationIdx = idx;
    if (currentStationIdx < 0) currentStationIdx = (int)stations.size() - 1;
    if (currentStationIdx >= (int)stations.size()) currentStationIdx = 0;
    stationCursor = currentStationIdx;
    streamState = STATE_CONNECTING;
    streamTitle = "Tuning " + stations[currentStationIdx].name + "...";
    pendingStreamStart = true;
    pendingStreamAt = millis() + delayMs;
}

static void applyVolume() {
    M5Cardputer.Speaker.setVolume(isMuted ? 0 : (uint8_t)volume);
}

// ============================================================================
// WiFi Helpers
// ============================================================================

static void connectSavedWifi() {
    if (savedSsid.length() == 0) {
        streamState = STATE_NO_WIFI;
        streamTitle = "Press [W] to setup WiFi";
        return;
    }

    stopStream();
    WiFi.mode(WIFI_STA);
    WiFi.disconnect(false);
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());
    streamState = STATE_WIFI_CONNECTING;
    streamTitle = "WiFi: " + savedSsid;
    wifiConnectStart = millis();
}

static void startWifiScan() {
    wifiScanning = true;
    wifiList.clear();
    wifiCursor = 0;
    wifiScroll = 0;

    WiFi.mode(WIFI_STA);
    int n = WiFi.scanNetworks(false, false);
    for (int i = 0; i < n; i++) {
        String s = WiFi.SSID(i);
        if (s.length() == 0) continue;
        // Deduplicate by keeping strongest signal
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

    // Logo badge
    canvas.fillRoundRect(3, 2, 46, 14, 3, COL_ACCENT);
    canvas.setTextColor(COL_BG, COL_ACCENT);
    canvas.setTextSize(1);
    canvas.setCursor(7, 5);
    canvas.print(ESPFM_NAME);

    // EQ preset pill
    if (audioOut) {
        String pre = audioOut->eq().getPresetName();
        int pw = pre.length() * 6 + 8;
        canvas.fillRoundRect(54, 2, pw, 14, 3, COL_PANEL_LIGHT);
        canvas.setTextColor(COL_ACCENT2, COL_PANEL_LIGHT);
        canvas.setCursor(58, 5);
        canvas.print(pre);
    }

    // Mute or Volume
    canvas.setTextColor(isMuted ? COL_ERR : COL_TEXT, COL_PANEL);
    canvas.setCursor(132, 5);
    if (isMuted) {
        canvas.print("MUTE");
    } else {
        int pct = (volume * 100) / MAX_VOLUME;
        canvas.printf("V:%d%%", pct);
    }

    // WiFi bars
    bool connected = (WiFi.status() == WL_CONNECTED);
    drawWifiIcon(180, 4, connected, connected ? WiFi.RSSI() : -100);

    // Battery %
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

    // Status pill & station index
    const char* badge = "READY";
    uint16_t badgeCol = COL_MUTED;
    switch (streamState) {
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

    // Station index / total + genre + bitrate
    canvas.setTextColor(COL_MUTED, COL_BG);
    canvas.setCursor(64, 27);
    if (!stations.empty()) {
        const RadioStation& st = stations[currentStationIdx];
        canvas.printf("%02d/%02d  %s", currentStationIdx + 1, (int)stations.size(), st.genre.c_str());
        if (streamBitrate.length() > 0) {
            canvas.setCursor(SCREEN_W - (streamBitrate.length() * 6) - 6, 27);
            canvas.setTextColor(COL_ACCENT, COL_BG);
            canvas.print(streamBitrate);
        }

        // Station name (large crisp text)
        canvas.setTextColor(COL_TEXT, COL_BG);
        canvas.setTextSize(2);
        canvas.setCursor(6, 42);
        String name = st.name;
        if (name.length() > 19) name = name.substring(0, 18) + ".";
        canvas.print(name);
    }

    // Marquee ICY StreamTitle
    canvas.setTextSize(1);
    canvas.fillRect(4, 62, SCREEN_W - 8, 12, COL_BG);
    canvas.setTextColor(COL_ACCENT, COL_BG);
    int maxChars = 37;
    if ((int)streamTitle.length() <= maxChars) {
        canvas.setCursor(6, 64);
        canvas.print(streamTitle);
    } else {
        String padded = streamTitle + "   *   " + streamTitle;
        if (millis() - lastMarqueeTick > 220) {
            lastMarqueeTick = millis();
            marqueeOffset++;
            if (marqueeOffset >= (int)streamTitle.length() + 7) marqueeOffset = 0;
        }
        canvas.setCursor(6, 64);
        canvas.print(padded.substring(marqueeOffset, marqueeOffset + maxChars));
    }

    // Spectrum / VU Visualizer panel
    canvas.fillRoundRect(5, 78, SCREEN_W - 10, 41, 4, COL_PANEL);
    canvas.drawRoundRect(5, 78, SCREEN_W - 10, 41, 4, COL_DIM);

    uint8_t levels[VIZ_BARS] = {0};
    if (audioOut && streamState == STATE_PLAYING && !isMuted) {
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

        // Background track
        canvas.fillRect(x, barAreaBottom - maxBarH, barW, maxBarH, COL_PANEL_LIGHT);

        // Segmented colored bars
        for (int s = 0; s < h; s += 3) {
            uint16_t col = COL_GOOD;
            if (s > 22) col = COL_ERR;
            else if (s > 14) col = COL_ACCENT2;
            else if (s > 7) col = COL_ACCENT;
            canvas.fillRect(x, barAreaBottom - s - 2, barW, 2, col);
        }

        // Peak cap
        if (ph > 1) {
            canvas.fillRect(x, barAreaBottom - ph, barW, 2, COL_TEXT);
        }
    }

    drawBottomHint("[,/.]Stn [;/.]Vol [E]EQ [L]List [W]WiFi");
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

    // EQ sliders panel
    canvas.fillRoundRect(6, 33, SCREEN_W - 12, 84, 4, COL_PANEL);
    canvas.drawRoundRect(6, 33, SCREEN_W - 12, 84, 4, COL_DIM);

    const int midY = 72;
    const int halfH = 27;
    // 0 dB line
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

        // Vertical rail
        canvas.fillRect(cx + 9, midY - halfH, 4, halfH * 2, COL_BG);

        // Filled bar from 0 dB
        int barH = (abs(g) * halfH) / 12;
        if (barH > 0) {
            uint16_t col = (g > 0) ? (sel ? COL_ACCENT : COL_GOOD) : (sel ? COL_ACCENT2 : COL_WARN);
            if (g > 0) {
                canvas.fillRect(cx + 7, midY - barH, 8, barH, col);
            } else {
                canvas.fillRect(cx + 7, midY, 8, barH, col);
            }
        }

        // Thumb knob
        int knobY = midY - (g * halfH) / 12;
        canvas.fillRoundRect(cx + 3, knobY - 3, 16, 6, 2, sel ? COL_TEXT : COL_MUTED);

        // Selection frame
        if (sel) {
            canvas.drawRoundRect(cx - 2, 37, 26, 76, 3, COL_ACCENT);
        }

        // dB value
        canvas.setTextColor(sel ? COL_TEXT : COL_MUTED, COL_PANEL);
        canvas.setCursor(cx + (g >= 10 || g <= -10 ? 0 : 3), 39);
        canvas.printf("%+d", g);

        // Frequency label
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
    // Blinking cursor
    if ((millis() / 400) % 2 == 0) {
        canvas.print("_");
    }

    canvas.setTextColor(COL_MUTED, COL_BG);
    canvas.setCursor(8, 102);
    canvas.print("Leave empty for open network");

    drawBottomHint("[Type]Password [Del]Erase [Enter]Connect");
}

static void renderUi() {
    canvas.fillSprite(COL_BG);
    switch (currentScreen) {
        case SCREEN_PLAYER:    drawPlayerScreen(); break;
        case SCREEN_STATIONS:  drawStationsScreen(); break;
        case SCREEN_EQ:        drawEqScreen(); break;
        case SCREEN_WIFI_LIST: drawWifiListScreen(); break;
        case SCREEN_WIFI_PASS: drawWifiPassScreen(); break;
    }
    canvas.pushSprite(0, 0);
}

// ============================================================================
// Keyboard Handling (Cardputer-Adv TCA8418 via M5Cardputer.Keyboard)
// ============================================================================

static void handlePlayerKey(const Keyboard_Class::KeysState& ks, char c) {
    char lc = tolower(c);

    // Station change: , / left arrow / a  (prev)  |  / / right arrow / d  (next)
    if (c == ',' || lc == 'a') {
        scheduleStreamStart(currentStationIdx - 1);
    } else if (c == '/' || lc == 'd') {
        scheduleStreamStart(currentStationIdx + 1);
    }
    // Volume: ; / up (louder)  |  . / down (quieter)
    else if (c == ';' || lc == '+') {
        isMuted = false;
        volume = min(MAX_VOLUME, volume + VOLUME_STEP);
        applyVolume();
        saveVolumePref();
    } else if (c == '.' || lc == '-') {
        isMuted = false;
        volume = max(0, volume - VOLUME_STEP);
        applyVolume();
        saveVolumePref();
    }
    // Mute
    else if (lc == 'm') {
        isMuted = !isMuted;
        applyVolume();
    }
    // Play/Pause
    else if (c == ' ') {
        if (streamState == STATE_PLAYING || streamState == STATE_BUFFERING) {
            stopStream();
            streamState = STATE_PAUSED;
            streamTitle = "Paused - [Space] Resume";
        } else {
            startStream(currentStationIdx);
        }
    }
    // Reload / Reconnect
    else if (lc == 'r') {
        startStream(currentStationIdx);
    }
    // Open Station List
    else if (lc == 'l') {
        stationCursor = currentStationIdx;
        currentScreen = SCREEN_STATIONS;
    }
    // Open Equalizer
    else if (lc == 'e') {
        currentScreen = SCREEN_EQ;
    }
    // Open WiFi Scanner
    else if (lc == 'w') {
        currentScreen = SCREEN_WIFI_LIST;
        renderUi();
        startWifiScan();
    }
    // Also support Enter on player to open station list
    if (ks.enter) {
        stationCursor = currentStationIdx;
        currentScreen = SCREEN_STATIONS;
    }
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
        scheduleStreamStart(stationCursor, 80);
    }
}

static void handleEqKey(const Keyboard_Class::KeysState& ks, char c) {
    char lc = tolower(c);
    if (!audioOut) return;

    // Band selection
    if (c == ',' || lc == 'a') {
        eqSelectedBand = (eqSelectedBand + EQ_BANDS - 1) % EQ_BANDS;
    } else if (c == '/' || lc == 'd') {
        eqSelectedBand = (eqSelectedBand + 1) % EQ_BANDS;
    }
    // Gain adjustment
    else if (c == ';' || lc == 'w' || c == '+') {
        audioOut->eq().setBandGain(eqSelectedBand, audioOut->eq().getBandGain(eqSelectedBand) + 1);
    } else if (c == '.' || lc == 's' || c == '-') {
        audioOut->eq().setBandGain(eqSelectedBand, audioOut->eq().getBandGain(eqSelectedBand) - 1);
    }
    // Cycle presets
    else if (lc == 'p') {
        uint8_t next = (audioOut->eq().getPresetIndex() + 1) % EQ_PRESET_CUSTOM;
        audioOut->eq().applyPreset(next);
    }
    // Reset flat
    else if (lc == '0') {
        audioOut->eq().applyPreset(0);
    }
    // Exit & save
    else if (lc == 'e' || c == '`' || c == 0x1b) {
        saveEqPrefs();
        currentScreen = SCREEN_PLAYER;
    }
    if (ks.enter) {
        saveEqPrefs();
        currentScreen = SCREEN_PLAYER;
    }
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
}

static void handleWifiPassKey(const Keyboard_Class::KeysState& ks) {
    for (auto ch : ks.word) {
        if (ch == '`' || ch == 0x1b) {
            currentScreen = SCREEN_WIFI_LIST;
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
}

static void handleKeyboard() {
    if (!M5Cardputer.Keyboard.isChange()) return;
    if (!M5Cardputer.Keyboard.isPressed()) return;

    auto ks = M5Cardputer.Keyboard.keysState();

    if (currentScreen == SCREEN_WIFI_PASS) {
        handleWifiPassKey(ks);
        return;
    }

    if (ks.word.empty() && ks.enter) {
        switch (currentScreen) {
            case SCREEN_PLAYER:    handlePlayerKey(ks, 0); break;
            case SCREEN_STATIONS:  handleStationsKey(ks, 0); break;
            case SCREEN_EQ:        handleEqKey(ks, 0); break;
            case SCREEN_WIFI_LIST: handleWifiListKey(ks, 0); break;
            default: break;
        }
        return;
    }

    for (auto ch : ks.word) {
        switch (currentScreen) {
            case SCREEN_PLAYER:    handlePlayerKey(ks, ch); break;
            case SCREEN_STATIONS:  handleStationsKey(ks, ch); break;
            case SCREEN_EQ:        handleEqKey(ks, ch); break;
            case SCREEN_WIFI_LIST: handleWifiListKey(ks, ch); break;
            default: break;
        }
    }
}

// ============================================================================
// Setup & Loop
// ============================================================================

void setup() {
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
    canvas.setCursor(86, 90);
    canvas.printf("v%s  + 5-Band EQ", ESPFM_VERSION);
    canvas.pushSprite(0, 0);

    // Initialize ES8311 speaker via M5Unified
    auto spkCfg = M5Cardputer.Speaker.config();
    spkCfg.sample_rate = 44100;
    spkCfg.stereo = true;
    spkCfg.dma_buf_count = 8;
    spkCfg.dma_buf_len = 256;
    spkCfg.task_priority = 2;
    M5Cardputer.Speaker.config(spkCfg);
    M5Cardputer.Speaker.begin();

    audioOut = new AudioOutputM5SpeakerEQ(&M5Cardputer.Speaker, 0);

    loadPreferences();
    applyVolume();
    loadStations();

    delay(700);
    lastBatteryPct = M5Cardputer.Power.getBatteryLevel();
    connectSavedWifi();
}

void loop() {
    M5Cardputer.update();
    handleKeyboard();

    uint32_t now = millis();

    // Delayed station tuning (smooth UI response)
    if (pendingStreamStart && (int32_t)(now - pendingStreamAt) >= 0) {
        pendingStreamStart = false;
        startStream(currentStationIdx);
    }

    // WiFi connection state machine
    if (streamState == STATE_WIFI_CONNECTING) {
        if (WiFi.status() == WL_CONNECTED) {
            startStream(currentStationIdx);
        } else if (now - wifiConnectStart > 15000) {
            streamState = STATE_NO_WIFI;
            streamTitle = "WiFi failed - [W] Setup";
        }
    }

    // Audio decoder pump
    if (mp3 && mp3->isRunning()) {
        if (!mp3->loop()) {
            stopStream();
            streamState = STATE_ERROR;
            streamTitle = "Stream lost - retrying...";
            lastReconnectAttempt = now;
        } else {
            if (streamState == STATE_BUFFERING || streamState == STATE_CONNECTING) {
                streamState = STATE_PLAYING;
            }
        }
    } else if (streamState == STATE_ERROR && WiFi.status() == WL_CONNECTED) {
        if (now - lastReconnectAttempt > 4000) {
            lastReconnectAttempt = now;
            startStream(currentStationIdx);
        }
    }

    // Periodic battery read
    if (now - lastBatteryCheck > 5000) {
        lastBatteryCheck = now;
        lastBatteryPct = M5Cardputer.Power.getBatteryLevel();
    }

    // Render UI (~25 FPS)
    if (now - lastUiDraw >= 40) {
        lastUiDraw = now;
        renderUi();
    }
}
