# ESP-FM — Web Radio Firmware for M5Stack Cardputer-Adv

Firmware radio internet berbasis WiFi untuk **M5Stack Cardputer-Adv** (ESP32-S3 + ES8311 audio codec + TCA8418 keyboard + ST7789V2 240×135 LCD) lengkap dengan **5-band graphic EQ**, visualizer spektrum real-time, daftar stasiun built-in & SD card, serta WiFi scanner langsung di perangkat.

## Fitur
- **WiFi Streaming (MP3 / Icecast / Shoutcast)** via `ESP8266Audio` + buffer 32 KB untuk playback stabil.
- **5-Band Real-Time Biquad Equalizer** (`60 Hz`, `230 Hz`, `910 Hz`, `3.6 kHz`, `12 kHz`) dengan rentang `-12 dB` hingga `+12 dB`, soft limiter, dan otomatis disimpan ke NVS (`Preferences`).
- **Preset EQ**: `FLAT`, `BASS`, `VOCAL`, `ROCK`, `TREBLE`, `WARM`, `CUSTOM`.
- **Audio Output Cardputer-Adv Native**: Menggunakan `M5Cardputer.Speaker` (M5Unified) sehingga mendukung codec **ES8311 + NS4150B speaker 1W** dan jack headphone **3.5mm** otomatis.
- **WiFi Scanner & Setup di Layar**: Tidak perlu hardcode SSID/password di kode. Tekan `W`, scan jaringan 2.4 GHz, pilih SSID, ketik password, otomatis tersimpan di NVS.
- **Search Stasiun Online (Radio Browser API)**: Tanpa perlu cari atau input URL manual! Tekan `S`, ketik nama/genre/kode negara (contoh: `jazz`, `lofi`, `rock`, `ID` untuk Indonesia, atau kosong untuk Top Global), pilih, langsung putar atau tekan `F` untuk simpan ke favorit di NVS.
- **12 Stasiun Radio Built-in** + favorit hasil search (maks. 16 di NVS) + dukungan stasiun kustom dari MicroSD (`/stations.txt`).
- **UI Bebas Flicker** (`M5Canvas` sprite buffer): status bar (WiFi, baterai, volume, preset EQ), marquee judul lagu (`StreamTitle`), dan visualizer spektrum 16-bar dengan peak hold.

## Kontrol Keyboard (Cardputer-Adv)

### Layar Utama (Now Playing)
| Tombol | Fungsi |
|---|---|
| `,` / `/` (atau `A` / `D`) | Stasiun sebelumnya / berikutnya |
| `;` / `.` (atau `+` / `-`) | Volume naik / turun |
| `M` | Mute / Unmute |
| `Space` | Pause / Resume |
| `R` | Reconnect / Reload stream |
| `L` / `Enter` | Buka Daftar Stasiun |
| `E` | Buka Equalizer 5-Band |
| `W` | Buka WiFi Scanner & Setup |

### Layar Equalizer (`E`)
| Tombol | Fungsi |
|---|---|
| `,` / `/` (atau `A` / `D`) | Pilih band EQ (`60` .. `12k`) |
| `;` / `.` (atau `W` / `S`) | Tambah / kurangi gain (`-12` .. `+12 dB`) |
| `P` | Ganti preset (`FLAT`, `BASS`, `VOCAL`, `ROCK`, `TREBLE`, `WARM`) |
| `0` | Reset ke `FLAT` |
| `Enter` / `E` / `Esc` | Simpan ke NVS & kembali |

### Layar Daftar Stasiun (`L`) & WiFi (`W`)
| Tombol | Fungsi |
|---|---|
| `;` / `.` (atau `W` / `S`) | Navigasi atas / bawah |
| `Enter` | Pilih / putar / konek |
| `R` | Rescan WiFi (di layar WiFi) |
| `Esc` / `` ` `` | Kembali |

## Stasiun Kustom via MicroSD (Opsional)
Buat file `/stations.txt` di kartu MicroSD dengan format:
```text
# Nama|Genre|URL_MP3_HTTP
Prambors Demo|Pop|http://example.com/stream.mp3
Radio Jazz|Jazz|http://example.com/jazz.mp3
```
Atau format singkat `Nama|URL`. Stasiun dari SD card akan muncul paling atas di daftar stasiun.

## Build Otomatis via GitHub Actions
Setiap push ke branch `main` (atau tag `v*`) otomatis menjalankan workflow `.github/workflows/build.yml` dan menghasilkan:
- `espfm-cardputer-adv-merged.bin` — file tunggal siap flash mulai alamat **`0x0`**
- `espfm-cardputer-adv-firmware.bin` — binary aplikasi saja (alamat **`0x10000`**)

Unduh dari tab **Actions → Build ESP-FM Firmware → Artifacts → `espfm-cardputer-adv-bin`**.

## Cara Flash
Menggunakan `esptool`:
```bash
esptool.py --chip esp32s3 --baud 921600 write_flash 0x0 espfm-cardputer-adv-merged.bin
```
Atau gunakan M5Burner / ESP Web Flasher pada alamat `0x0`.
