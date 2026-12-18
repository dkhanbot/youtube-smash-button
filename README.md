# Smash Button

One big, kid-proof button that skips whatever is playing on a YouTube TV app. Smash it during a
video and the TV jumps to the next one. Smash it during an ad and it presses the ad's **Skip**
button (waiting for it to appear, if needed).

It runs on a battery (for weeks on a charge, depending on use), sleeps when nobody's using it,
and wakes up when you press it. It can also send your phone a message when it wakes, when it goes
to sleep, and when the battery runs low.

It links to the TV the same way the YouTube phone app does (*Link with TV code*), so it works with
any TV or streaming stick running the YouTube app. It was built and tested with an LG TV.

## How it works

- **Press:** if a skippable ad is playing, the button skips the ad. Otherwise it skips to the next
  video.
- **Mashing is fine:** after a press, the button ignores further presses until the TV confirms the
  skip (usually 1-2 seconds, 5 at most). You can also set a minimum time between skips.
- **Sleep:** after 30 minutes without a press (adjustable), it goes into deep sleep and uses almost
  no power. The next press wakes it, joins Wi-Fi, reconnects to the TV and does the skip. That
  first press takes a few seconds longer.
- **Unskippable ads** can't be skipped by anyone, so the button does nothing during them.

## Parts

| Part | Notes |
|---|---|
| [Seeed Studio XIAO ESP32-C5](https://wiki.seeedstudio.com/xiao_esp32c5_getting_started/) | Has a LiPo charger and battery pads built in. Use the external antenna that comes with it. |
| Arcade button with a microswitch | Any size. Uses the switch's normally-open (NO) contacts. |
| Single-cell 3.7 V LiPo | Anything from about 450 mAh up. 2000 mAh lasts a long time. |
| A box | A small project box or arcade button enclosure. |
| USB-C panel-mount extension (optional) | For charging without opening the box. |

## Wiring

```
Arcade button NO contact ──── D0 (GPIO1)
Arcade button COM contact ─── GND

LiPo + ───────────────────── BAT+ pad (underside of the XIAO)
LiPo - ───────────────────── BAT- pad
```

- No resistor is needed for the button. The firmware uses the chip's internal pull-up and keeps
  it on during deep sleep, so a press can wake the board.
- The battery voltage is read through the XIAO's own sense circuit. No extra wiring is needed.
- **Optional low-battery LED:** an LED from D2 (GPIO25) to GND through a 330 Ω to 1 kΩ resistor,
  with `HAS_LED` set to `1` in [firmware/main/config.h](firmware/main/config.h). It's off by
  default; the phone messages do the same job.
- Insulate the board and battery, for example with Kapton tape. Don't seal a LiPo in expanding
  foam: the pouch can swell as it ages and needs a little room.

## Build and flash

You need [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c5/get-started/)
5.5 or later.

```sh
cd firmware
. ~/esp/esp-idf/export.sh
idf.py build
idf.py -p /dev/cu.usbmodem101 flash monitor   # your serial port may differ
```

The target (`esp32c5`) and all options come from `sdkconfig.defaults`. If you change that file,
delete `firmware/sdkconfig` before building, or the old values win.

## Set up

1. **Power it on.** With no settings yet, the button starts a Wi-Fi network called **Smash Button
   Setup**.
2. **Join that network on your phone.** A setup page opens (or go to http://192.168.4.1).
3. **Pick your home Wi-Fi** and enter its password.
4. **Link the TV.** On the TV, open YouTube, go to **Settings → Link with TV code**, and type the
   code it shows into the setup page.

That's it. The button joins your Wi-Fi and is ready to smash.

To change Wi-Fi later, hold the button for 10 seconds to start setup again.

## The status page

While the button is awake, open **http://smash-button.local** from any device on the same network.
The page shows:

- battery level (and whether it's charging), Wi-Fi signal strength and what the TV is playing
- a **SMASH** button, for testing from your phone
- **Link a TV**, to pair a different TV
- **Timers**: the sleep timer and the minimum time between skips
- **Phone alerts**, with a test button
- **Firmware update**, to install a new `.bin` over Wi-Fi

The button has to be awake to show the page. Press it first, which also skips on the TV.

## Phone alerts

The button sends messages through [ntfy](https://ntfy.sh), a free push notification service:

- when it wakes up, and when it goes to sleep, with the battery level
- when the battery gets low, and again when it's very low
- when it's plugged in and charging, and when the battery is full

The board can't read its charger directly, so it goes by the battery voltage, which steps up
about 30 mV when it's plugged in. While asleep it checks every 15 minutes, so a "charging"
message can take up to half an hour.

To get them, install the ntfy app and subscribe to the topic shown on the status page. Each button
makes up its own random topic the first time it starts. Anyone who knows a topic can read its
messages, so keep yours to yourself.

## Updating over Wi-Fi

Use **Firmware update** on the status page, or from a computer:

```sh
curl -H "Content-Type: application/octet-stream" \
     --data-binary @firmware/build/smash_button.bin http://smash-button.local/update
```

The button restarts with the new firmware. If the new firmware can't start or can't get onto
Wi-Fi, the button goes back to the previous version on its own.

## Other tools

- **[tools/yt_remote.py](tools/yt_remote.py)** is the Python prototype (standard library only). It
  pairs with a TV, skips videos and ads, and serves a big on-screen NEXT button. Run it with no
  arguments for usage.
- **[firmware/test/run.sh](firmware/test/run.sh)** runs host tests for the TV message parser and
  ad-skip logic on your computer (needs ESP-IDF for cJSON).

## Limitations

- *Link with TV code* isn't an official public API. YouTube could change it, and the button would
  stop working until the code is updated.
- With YouTube Premium there are no ads, so the button only skips videos.

## License

[MIT](LICENSE)
