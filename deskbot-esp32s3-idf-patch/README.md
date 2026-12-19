# Deskbot (ESP32-S3 N16R8 · ESP-IDF)

Robot mic de birou cu ochi expresivi pe OLED, ascultare vocală (**WakeNet „Hi ESP”**), cameră **OV5640** pentru detecție de prezență și viziune AI, **server web permanent** accesibil din rețea (desktop & telefon) și rezervă automată **Groq → Gemini**.

Licență: **GNU GPL v3.0** (`LICENSE`).

---

## Funcționalități principale

- **Ochi expresivi OLED 128×64** (`eyes.h`, SSD1306 / SH1106): 9 expresii (`neutral`, `happy`, `sad`, `think`, `angry`, `sleepy`, `love`, `surprised`, `wink`), clipit natural, urmărirea privirii după mișcare, mod compact pentru subtitrări (21 col.), animație de confuzie și indicator de ascultare.
- **Activare microfon I2S configurabilă**:
  - `0` — Wake word **„Hi ESP”** (ESP-SR WakeNet9 stocat în flash)
  - `1` — Buton **BOOT** (scurt pentru ascultare)
  - `2` — Mereu ascult
- **Cameră OV5640**: detecție de prezență / urmărire cu privirea și captură poză la cerere (`GET /api/cam`) fără conflict I2C cu ecranul OLED (`I2C_NUM_0` pentru OLED, `PORT1`/SCCB pentru cameră).
- **AI cu fallback automat Groq → Gemini** (`ai.cpp`):
  - **STT (transcriere vocală)**: `whisper-large-v3-turbo` (Groq) → `gemini-2.5-flash` (Gemini)
  - **Chat**: `llama-3.3-70b-versatile` (Groq) → `gemini-2.5-flash` (Gemini)
  - **Vision**: `meta-llama/llama-4-scout-17b-16e-instruct` (Groq) → `gemini-2.5-flash` (Gemini)
  - Cheile API pot fi schimbate oricând din panoul web `/config` (salvate în NVS; `-` șterge cheia).
- **Comenzi locale rapide**: `care e IP?`, `cât e ceasul?`, `trezește PC` (Wake-on-LAN), `ce vezi?`, `citește asta`.
- **Server web permanent pe portul 80 (mobile-friendly)** + **mDNS** (`espressif/mdns`):
  - Accesibil în rețeaua WiFi la **`http://<IP-ul-robotului>`** (afișat pe OLED la pornire și la comanda „care e IP?”) sau la **`http://deskbot.local`**.
  - `http://localhost` funcționează doar local pe dispozitivul de pe care deschizi browserul, nu către robot.
  - În lipsa unui WiFi salvat sau dacă ții apăsat **BOOT** 3 secunde, robotul pornește hotspot-ul **`Deskbot-Setup`** la **`http://192.168.4.1`**.

---

## Rute HTTP ale serverului de pe ESP32-S3

| Rută | Metodă | Descriere |
| --- | --- | --- |
| `/` | `GET` | Panou web responsive (previzualizare OLED, expresii, text, chat AI, cameră) |
| `/config` | `GET` | Configurare WiFi, chei Groq / Gemini, mod microfon, MAC WoL și pini NVS |
| `/save` | `POST` | Salvează setările în NVS și repornește robotul |
| `/api/status` | `GET` | Stare JSON (`ip`, `mdns`, `ssid`, `rssi`, `mood`, `subtitle`, heap/PSRAM, uptime) |
| `/api/mood` | `POST` | Schimbă expresia ochilor (`{"mood":"happy"}`) |
| `/api/say` | `POST` | Afișează text pe OLED (`{"text":"Salut!","mood":"happy"}`) |
| `/api/chat` | `POST` | Trimite o comandă locală sau întrebare AI (`{"message":"..."}`) |
| `/api/wake` | `POST` | Declanșează ascultarea microfonului |
| `/api/show-ip` | `POST` | Afișează IP-ul și `deskbot.local` pe ecranul OLED |
| `/api/cam` | `GET` | Captură JPEG live de la camera OV5640 |
| `/license` | `GET` | Notă licență GNU GPL v3.0 |

---

## Pinout implicit (ESP32-S3 N16R8)

| Periferic | Pini GPIO |
| --- | --- |
| OLED I2C (`SSD1306` / `SH1106`) | `SDA = 41`, `SCL = 42` |
| Microfon I2S | `SCK = 1`, `WS = 2`, `SD = 14` |
| Pini `LOW` (masă extra) | `47, 21` |
| Pini `HIGH` (3.3V extra) | `3` |
| Cameră (`XCLK,SIOD,SIOC,D0..D7,VS,HR,PCLK`) | `15,4,5,11,9,8,10,12,18,17,16,6,7,13` |

> Evită pinii rezervați pe ESP32-S3 N16R8: **GPIO 26–37** (Flash / Octal PSRAM), **19–20** (USB nativ) și **43–44** (UART0).

---

## Partiții Flash (16 MB)

| Partiție | Tip / SubTip | Offset | Dimensiune |
| --- | --- | --- | --- |
| `nvs` | `data / nvs` | `0x9000` | 24 KB |
| `phy_init` | `data / phy` | `0xF000` | 4 KB |
| `factory` | `app / factory` | `0x10000` | 4 MB |
| `model` | `data / spiffs` | `0x410000` | 4 MB |
| `storage` | `data / spiffs` | `0x810000` | 1 MB |

---

## Compilare și flashing

### Local cu ESP-IDF (5.4.1+)

```bash
cd deskbot/firmware/idf
idf.py set-target esp32s3
idf.py build
idf.py -p PORT_COM flash monitor
```

### Scriere binar combinat (`deskbot-merged.bin`)

```bash
esptool.py --chip esp32s3 --port PORT_COM write_flash 0x0 deskbot-merged.bin
```

### CI/CD automat

- **GitLab CI** (`.gitlab-ci.yml`): după `git push`, descarcă `dist-bin/deskbot-merged.bin` din *Build → Pipelines → build-firmware*.
- **GitHub Actions** (`.github/workflows/firmware.yml`): compilează automat firmware-ul ESP-IDF și sketch-ul `hwtest`.

---

## Notă pentru serverul Python opțional

Dacă folosești și `deskbot/phone/deskbot_server.py`:
- Păstrează fișierul existent `deskbot/phone/deskcam.py` în proiect.
- Setează variabila de mediu `DESKBOT_TOKEN` cu o valoare unică (înlocuiește tokenul implicit `"schimba-ma"`).

---

## Licență

Copyright © 2026 Ernest Bodisteanu.  
Acest proiect este distribuit sub licența **GNU General Public License v3.0 or later** — vezi fișierul `LICENSE` pentru textul complet.
