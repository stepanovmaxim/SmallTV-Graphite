# SmallTV Graphite

Custom firmware for the **GeekMagic SmallTV-PRO** desk clock (classic ESP32, 8 MB flash, 240×240 ST7789).
The clock fetches everything itself; no server or cloud account is needed.

Interface languages: **English, Deutsch, Español, Русский** (screens and settings page).

![Screens](docs/screens.png)

## Features

- **Clock** with date, current temperature, humidity, next rain and public holidays.
- **Forecast** for today and the next four days, animated icons and weather background.
- **Backup forecast** from Open-Meteo when AEMET has not answered for half an hour.
- **Official AEMET warnings** (yellow, orange, red).
- **News** from 24 built-in RSS feeds in four languages, plus one feed of your own.
- **Exchange rates**: up to four pairs from 34 currencies and 8 cryptocurrencies.
- Screen order, on/off and duration of each screen, time zone, day/night brightness, night mode.
- Wi-Fi setup hotspot, static IP, optional password for the settings page, update over the air with rollback.

Weather and warnings come from AEMET, so they work **for Spain only**. The backup forecast finds the place by the town
name in the settings; warnings have no backup. Holidays are those of Gijón, Asturias
(`HOLIDAYS` and `holidaysOfYear` in `firmware/src/sources.inc`). Clock, news and rates work anywhere.

## Download

Ready-made image: [`build/SmallTV-Graphite-2.9.0.bin`](build/SmallTV-Graphite-2.9.0.bin)
([SHA-256](build/SmallTV-Graphite-2.9.0.bin.sha256)). See *Install* below.

## Build

```
cd firmware
python -m platformio run -e smalltv_pro
```

The image is `firmware/.pio/build/smalltv_pro/firmware.bin`. Fonts are already generated;
`python tools/make_fonts.py` (needs Pillow) rebuilds `firmware/include/fonts_gen.h`.

## Install

**At your own risk.** Only the SmallTV-PRO with a classic ESP32 and 8 MB flash is supported; other SmallTV models use
different chips. A bad flash may need a UART adapter to recover.

1. Open the update page of the stock firmware (`http://<clock address>/update`) and upload the image
   from `build/` (or your own `firmware.bin`).
2. The partition layout is the same as in the stock firmware. Later updates go through the *Firmware* section of the
   settings page. A new image confirms itself after 90 s with Wi-Fi; if it restarts before that, the previous one is
   booted again.

## Setup

- With no known network at power-on the clock opens the hotspot `SmallTV-Graphite`. The password and address are on its
  screen. Once running, it does not open the hotspot when Wi-Fi drops, it just reconnects.
- Open the address shown on the *Connection* screen, or `http://smalltv.local`, and choose the language at the top.
- Get a free weather key at [opendata.aemet.es](https://opendata.aemet.es) and enter it with your municipality, station
  and warning zone codes. The key is stored only in the clock.

Touch pad: a tap shows the next screen, a long touch the connection screen, a 10 s hold resets the network settings.

## HTTP

| Path | What it does |
|---|---|
| `/` | settings |
| `/api/state` | state as JSON (version, memory, Wi-Fi level, last error, last reset reason) |
| `/screen.bmp?s=0` | screenshot: 0 clock, 1 forecast, 2 news, 5 warnings, 6 rates, 7 connection; `&demo=1` adds sample data |

## Notes

- TLS certificates are not verified, to save memory. Only public data and the AEMET key travel over these connections.
- The settings page is plain HTTP, meant for a home network. Do not expose it to the internet.
- `server/` is an earlier version of the data service. The firmware no longer uses it.

## Credits

Data: [AEMET](https://www.aemet.es) (© AEMET), [Open-Meteo](https://open-meteo.com) (CC BY 4.0), [open.er-api.com](https://www.exchangerate-api.com),
[CoinGecko](https://www.coingecko.com), Coinbase, and the news sites whose feeds you choose.
Fonts: [Inter](https://rsms.me/inter/) (SIL OFL 1.1), [Tabler Icons](https://tabler.io/icons) (MIT).
Libraries: [LovyanGFX](https://github.com/lovyan03/LovyanGFX), [ArduinoJson](https://arduinojson.org).
