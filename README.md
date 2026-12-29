# BOX-3 market ticker, weather and voice

The ESP32-S3-BOX-3 fetches Nasdaq-100 (`^NDX`) and Nifty 50 (`^NSEI`) directly from Yahoo Finance's public chart endpoint over HTTPS. No Mac service, Home Assistant instance, or market-data key is needed at runtime. Each index shows its name, latest price, and change from the previous official close, colored green when up and red when down, plus a small five-minute chart. During trading hours the chart shows today's session, labeled LIVE (delayed). When the market is closed, it shows the most recent session, labeled CLOSED with that session's date. Quotes can be delayed. The endpoint is unofficial and has no availability guarantee.

## Build and configure

On Windows PowerShell, set `$env:PYTHONUTF8 = "1"` before building so the ESP-SR model packer can print its progress.

If updating an existing `sdkconfig`, enable the 18 and 36 px Montserrat fonts in LVGL and set `CONFIG_WS_BUFFER_SIZE=4096`. ESP-IDF preserves existing settings over `sdkconfig.defaults`. The WebSocket upgrade request includes a Google ID token and can exceed the stock 1 KiB limit even though audio messages have a separate larger buffer.

1. Activate ESP-IDF 5.4 or newer (for example, `. ~/esp/esp-idf-v5.4/export.sh`) and change to this directory. If `export.sh` says its Python virtual environment is missing because your default Python changed since installing ESP-IDF, set `IDF_PYTHON_ENV_PATH` to the existing environment under `~/.espressif/python_env/` first.
2. Optionally configure voice as described below, then run `idf.py build`. To try it on the BOX-3, connect USB to the main unit (not the stand), then run `idf.py -p <serial-port> flash monitor`. Use a **full flash**, not `app-flash`: the app partition grew and the `model` partition contains WakeNet. NVS stays at the same offset. Flashing replaces the device's current application.
3. Open Espressif's **ESP BLE Provisioning** app on your phone. Scan the QR code on the BOX-3 and choose your 2.4 GHz Wi-Fi network. If your app offers manual setup, select the displayed `PROV_...` device and enter the setup code shown on the BOX-3.

The QR code includes a one-time Bluetooth setup code, not your Wi-Fi password. Provisioning is encrypted and requires the displayed code; Wi-Fi settings are saved in the device's flash, not in the project or firmware image. Long-press **Hold: Wi-Fi** to pair again. This changes Wi-Fi only, not the weather location or voice account.

## Widgets

Tap **Markets** or **Weather**. Markets refresh every two minutes. To set the weather location without a phone, tap **Weather > Search city**, type at least two letters, tap **Find**, then select a match by region and country. **Edit** changes the search; **Cancel** leaves the saved location alone. Only the BOX-3 needs internet access.

Alternatively, **Phone QR** opens a local HTTP page for city search or manual coordinates. Scan on a phone on the same trusted Wi-Fi with direct access to the BOX-3 and tap **Save on device**. The link stops working after one save, five minutes, closing the overlay or leaving Weather.

City searches go to [Open-Meteo](https://open-meteo.com/). The device saves the selected coordinates and label in NVS and sends coordinates to Open-Meteo over HTTPS for current conditions every ten minutes. The weather symbol is drawn locally from the condition code and day/night flag. Temperature is Celsius, wind is km/h. Failed updates retain the last reading with a stale indicator.

**Indoor** shows the BOX-3 sensor dock's AHT30 temperature and relative humidity, sampled about every ten seconds. No city or internet connection is required for indoor readings. The dock is optional: if the sensor is absent the widget says so and retries automatically. These readings stay on the device.

To add a widget, register a title and page constructor in `widgets` in `main/main.c`. The constructor runs under the LVGL lock. Keep network I/O in a worker like `weather_worker`, use `widget_online()` to wait for Wi-Fi and time, and take the display lock only to update controls.

## Optional realtime voice

Run `idf.py menuconfig`, enable **Voice assistant on BOX-3**, and enter your compatible relay's HTTPS base URL without a trailing slash. Keep `sdkconfig` and configured binaries private. No Azure key or Google client secret goes on the board. The relay must support Google device sign-in (`POST /auth/google/device`, `/auth/google/token`, `/auth/google/refresh`) and bearer-authenticated `wss://<host>/realtime` with 24 kHz PCM audio.

When **Sign in to Voice AI** appears, scan the QR or open `https://www.google.com/device`, enter the short code shown beside the QR, and approve with an allowed Google account. The QR contains only Google's public URL, not a code or token. Tap the screen to return to the widgets while authorization continues. Tap **Tap for Google sign-in** in the status line to reopen it. An expired code disappears; use the new code when the relay issues one. Sign-in does not change Wi-Fi settings.

The device stores the refresh token in NVS. Erase flash before transferring ownership; this also clears Wi-Fi and location.

Say **Hi ESP**, then ask your question when **Listening** appears. ESP-SR runs locally on 16 kHz audio; only the triggered turn is sent at 24 kHz. Silence ends the turn, with a 12-second cap. Or hold **BOOT** to talk and release to send. Wake detection pauses during replies to avoid triggering on the speaker; use BOOT to interrupt. By default the realtime connection stays warm while voice is enabled. Set an idle timeout in menuconfig to trade reconnect latency for lower relay usage. An open session may incur backend charges.

### On-device checks

After a full flash, verify both charts, change the weather location twice, reboot and check that it persists. Verify that an old QR link no longer saves. Check indoor readings with the sensor dock connected, then remove it and check that outdoor weather still works. With voice enabled, dismiss and reopen the Google QR, sign in, try a wake-word turn and a BOOT turn while navigating tabs, and repeat after a Wi-Fi interruption. Confirm the relay receives no idle microphone audio.

The display uses a 20-row DMA buffer rather than the BSP's 100-row default to leave internal memory for Wi-Fi, the setup server and the voice relay. The microphone and speaker stacks live in PSRAM; tasks that write NVS keep internal stacks. If setup fails, check the serial log for `weather` and `voice` diagnostics before changing Wi-Fi.
