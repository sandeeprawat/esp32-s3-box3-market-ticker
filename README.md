# BOX-3 market ticker

The ESP32-S3-BOX-3 fetches market data directly from Yahoo Finance's public chart endpoint over HTTPS. No Mac service, Home Assistant instance, or market-data key is needed at runtime. By default it shows Nasdaq-100 (`^NDX`), Nifty 50 (`^NSEI`), Bitcoin (`BTC-USD`) and USD/INR (`USDINR=X`), two per page; swipe left or right to change pages.

Each ticker shows its name, latest price, and change from the previous official close, colored green when up and red when down, plus a small chart. During trading hours the chart shows today's session, labeled LIVE (delayed). The chart fills in proportionally as the session progresses. When the market is closed, it shows the most recent session, labeled CLOSED with that session's date. Quotes can be delayed. The endpoint is unofficial and has no availability guarantee.

> **Status:** The two-ticker version has run on a BOX-3. The paged widgets, ESP-SR wake word, and realtime voice build successfully but have not yet been tested on hardware.

## Add a ticker or widget

Tickers are listed in `main/widgets_config.c`. To add one, define a `market_t` with a display name, a Yahoo symbol, a POSIX time zone, the session's opening and closing minute in that zone, and the bar interval, then add `TICKER(&your_market)` to `widgets[]`. For example, a gold-futures widget:

```c
static const market_t gold = {"Gold", "GC=F", "EST5EDT", 0, 24 * 60, 15};
```

For markets that trade around the clock, use 0 to 1440 minutes. One session can hold up to 128 bars (`MAX_POINTS` in `main/market.h`). For a new kind of widget, implement `widget_type_t` (`create` and `refresh`, see `main/widget.h` and `main/ticker_widget.c`) and add it to `widgets[]`. Each widget is 308x110 pixels and is refreshed at its own interval.

## Voice assistant

Say **"Hi ESP"** or tap the status bar at the bottom of the screen to talk. Detection of the wake word uses Espressif ESP-SR WakeNet entirely on the device. The audio is not sent anywhere until the wake word is heard or you tap. After that, the conversation is streamed to a Voice AI relay (a separate WebSocket service in front of Azure OpenAI Realtime that handles Google sign-in). After it answers, you have six seconds to reply without saying the wake word again. Tap during an answer to interrupt it.

Voice is off unless you set the relay URL. Run `idf.py menuconfig` and set **Voice assistant > Relay URL**, or create a `sdkconfig.local` file (not committed) with:

```
CONFIG_VOICE_RELAY_URL="https://<your-relay>"
```

The relay must have Google sign-in enabled, and your Google account must be on its allow list. On first use, the BOX-3 shows a QR code and sign-in code; open the link on your phone and enter the code. The device then keeps a refresh token in its flash. The voice, speaker volume, microphone gain, and idle timeout are also under **Voice assistant**. To use another wake word, choose a different WakeNet model under **ESP Speech Recognition**.

## Build and configure

1. Activate ESP-IDF 5.4 or newer (for example, `. ~/esp/esp-idf-v5.4/export.sh`) and change to this directory. If `export.sh` says its Python virtual environment is missing because your default Python changed since installing ESP-IDF, set `IDF_PYTHON_ENV_PATH` to the existing environment under `~/.espressif/python_env/` first.
2. Run `idf.py build`. To try it on the BOX-3, connect USB to the main unit (not the stand), then run `idf.py -p <serial-port> flash monitor`. Flashing replaces the device's current application and writes the wake-word model to the `model` partition.
3. Open Espressif's **ESP BLE Provisioning** app on your phone. Scan the QR code on the BOX-3 and choose your 2.4 GHz Wi-Fi network. If your app offers manual setup, select the displayed `PROV_...` device and enter the setup code shown on the BOX-3.

The QR code includes a one-time Bluetooth setup code, not your Wi-Fi password. Provisioning is encrypted and requires the displayed code; Wi-Fi settings are saved in the device's flash, not in the project or firmware image. Hold the status bar for three seconds to pair again. The device needs internet access and network time; it does not need the computer after flashing.
