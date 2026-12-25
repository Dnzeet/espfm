#pragma once

#include <Arduino.h>

// Firmware metadata
#define ESPFM_NAME        "ESP-FM"
#define ESPFM_VERSION     "1.1.0"

// Display (M5Cardputer-Adv: 1.14" ST7789V2, 240x135)
#define SCREEN_W          240
#define SCREEN_H          135

// MicroSD Card SPI pins (M5Cardputer-Adv)
#define SD_SPI_SCK_PIN    40
#define SD_SPI_MISO_PIN   39
#define SD_SPI_MOSI_PIN   14
#define SD_SPI_CS_PIN     12

// Audio streaming buffer (bytes) - 48KB for smooth WiFi buffering while keeping heap for search/UI
#define AUDIO_BUFFER_SIZE (48 * 1024)
#define DEFAULT_VOLUME    140
#define VOLUME_STEP       10
#define MAX_VOLUME        255

// Equalizer
#define EQ_BANDS          5
#define EQ_MIN_DB         (-12)
#define EQ_MAX_DB         (12)

// Spectrum visualizer bars
#define VIZ_BARS          16

// NVS Preferences namespace
#define PREFS_NAMESPACE   "espfm"

// Theme colors (RGB565)
#define COL_BG            0x0842  // deep midnight slate
#define COL_PANEL         0x10A4  // card panel
#define COL_PANEL_LIGHT   0x1906  // elevated panel
#define COL_ACCENT        0x07FF  // cyan neon
#define COL_ACCENT2       0xFBE0  // amber gold
#define COL_GOOD          0x07E8  // bright green
#define COL_WARN          0xFD20  // orange
#define COL_ERR           0xF986  // coral red
#define COL_TEXT          0xFFFF  // pure white
#define COL_MUTED         0x8410  // slate gray
#define COL_DIM           0x4228  // dim divider
