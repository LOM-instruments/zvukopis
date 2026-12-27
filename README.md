# Zvukopis

A pocket recorder for sonic moments, built on the Waveshare
[ESP32-S3-ePaper-3.97](https://www.waveshare.com/esp32-s3-epaper-3.97.htm?&aff_id=193968)
board (affiliate link): a 3.97" e-paper screen, a side rocker switch, a microphone, a speaker,
a microSD slot and a battery, in a 3D-printed case.

**Everything about using and building Zvukopis is on the project page,
[zvukopis.lom.audio](https://zvukopis.lom.audio).** It has the
web flasher (install the firmware from the browser, no tools needed), the
build guide with the case files, the user guide and the specification.

This file is for people who want to build the firmware themselves, change it,
or find their way around the source.

> **Warning: experimental firmware.** The idea and concept are
> [Jonáš Gruska](https://lom.audio)'s; the programming was done by an LLM
> in conversation with him. The code was tested on the device
> as it went and never audited. It may lose a recording, drain the battery or
> fail in a way nobody has seen yet. It comes with no warranty of any kind; see
> the licence.

## Where to read what

- [User guide](https://zvukopis.lom.audio/guide.html): every screen and setting. Its source is [docs/guide.md](docs/guide.md).
- [Building one](https://zvukopis.lom.audio/#build): what you need, and how the board, the speaker, the battery and the case go together.
- [Specification](https://zvukopis.lom.audio/tech-spec.html): the audio chain, the file format, levels and limits of
  this board with this firmware, measured where it says so. Its source is [docs/tech-spec.md](docs/tech-spec.md).
- [Releases](https://github.com/LOM-instruments/zvukopis/releases): every released version of the firmware, with its notes.

## The case

The case is in [docs/case/](docs/case/): an STL for printing, a STEP file for
changing it and an exploded view, with a list of the versions. The parts and the build steps are on the project page.

## Building the firmware

**Without any tools:** the project page installs the newest release from
Chrome or Edge. Nothing below is needed for that.

**From source:** [PlatformIO](https://platformio.org) with the `espressif32`
platform. `pio run -t upload` builds and flashes.

`platformio.ini` has two environments. `esp32s3-epaper` is the one for development. `release` is the same firmware without any baked-in
Wi-Fi credentials; it is what the web flasher ships. The platform and the libraries are pinned to exact versions, the ones the published firmware was
built and tested with: `lib/tinyusb_audio` is compiled against the TinyUSB inside that Arduino core, so a different platform version is a different USB stack.

Wi-Fi credentials are not in the code: they are saved from the web interface.
For development, `src/wifi_config.example.h` can be copied to
`src/wifi_config.h` (ignored by git) to bake in a network.

`scripts/make_release.py`
builds the `release` environment (and checks the binary for credentials), copies the binaries
into `docs/firmware/` and writes the flasher's manifest. With `--publish` it
also commits that, pushes, and creates a
[GitHub Release](https://github.com/LOM-instruments/zvukopis/releases) tagged
with the version, the binaries attached and notes made from the commits since
the previous release. The version (date and commit) is what Settings on the
device shows. A fork has to point the script and `docs/` at its own repository first.

Every push is built by GitHub Actions (`.github/workflows/build.yml`).

## Testing over USB

The firmware takes one-letter commands on its USB serial port, listed in `src/main.cpp`: they move and press the side switch, start and stop a recording, list the files and send a picture of the screen.
`scripts/serial_session.py` drives them and saves the pictures as PNG files:

    python3 scripts/serial_session.py /dev/cu.usbmodem101 wait:6 send:s wait:4

It needs pyserial, which PlatformIO's own Python has. A build with `-DSERIAL_TEST_COMMANDS` adds a few more commands that a released firmware should not have, such as deleting a moment.

After a crash, `scripts/coredump.py` reads the core dump the firmware left in flash and prints every task's backtrace.

## The guide in the firmware

`docs/guide.md` is the one source of the user guide. The guide page lays it out with pictures, and every build takes it in
(`scripts/embed_guide.py`), so the device keeps it in its library. A change to the guide reaches the website with a push and the devices with the next release.

## Layout

- `src/` the firmware: `ui.cpp` (screens, input), `audio.cpp` (codec,
  recording, playback), `storage.cpp` (SD card, WAV files), `transfer.cpp`
  (web interface), `networks.cpp` (Wi-Fi), `clock.cpp` (RTC, NTP, time zone),
  `config.cpp` (tags, schedule), `spectrum.cpp` (FFT analysis),
  `cardreader.cpp` (USB mass storage), `usbmic.cpp` (USB microphone), `library.cpp` (documents),
  `motion.cpp` (tilt), `board_power.cpp` (battery, power chip), `main.cpp` (sleep, scheduler, serial commands).
- `lib/` the e-paper driver (Waveshare), the ES8311 codec driver (Espressif),
  a copy of the Arduino `WebServer` library, hardened (its `NOTICE.md` lists
  the changes), TinyUSB's audio class with a patched device driver
  (`tinyusb_audio`) and a small name server for the hotspot (`CaptiveDns`).
- `scripts/` tools: `make_fonts.py` renders the UI fonts, `import_quotes.py`
  builds the sleep-screen quotes, `serial_session.py` drives the device over
  USB for testing, `make_release.py` prepares the web flasher, `embed_guide.py` takes the
  user guide into every build, `make_icons.py` renders the icons, `coredump.py` reads a crash.
- `docs/` the project page with the web flasher, the guide and the specification, served by GitHub Pages; `docs/case/` the case.
- `library/` a sample document for the device's library, the
  chapter *Sounds* from Thoreau's *Walden*.

## Problems and ideas

If something does not work, or you miss a feature, [report a problem or suggest a feature](https://github.com/LOM-instruments/zvukopis/issues/new/choose) here on GitHub. Please say which firmware version you have; *Firmware update* in Settings shows it.

**Neither Jonáš Gruska nor LOM gives any guarantee for this project: you use it at your own responsibility.** We read every request, but we do not promise to fix every problem or to build every feature that is asked for.

## Licence

MIT, see `LICENSE`. The third-party parts under `lib/` keep their own
licences, listed below and, with their texts, in `THIRD-PARTY.md`.

## Credits

- Idea and concept: Jonáš Gruska ([LOM](https://lom.audio)).
- Programming: an LLM, working with him.
- Fonts: [Atkinson Hyperlegible Next and Mono](https://www.brailleinstitute.org/freefont/)
  by the Braille Institute of America, rendered to bitmaps unaltered.
- Sleep-screen quotes: Pauline Oliveros.
- E-paper driver: Waveshare. ES8311 driver: Espressif (Apache 2.0).
  `WebServer`: the Arduino core for ESP32 (LGPL 2.1), changed as its `NOTICE.md` lists.
- USB audio: [TinyUSB](https://github.com/hathach/tinyusb) (MIT). Drawing: Adafruit GFX (BSD).
  Power chip: XPowersLib (MIT).
- Web flasher: [ESP Web Tools](https://esphome.github.io/esp-web-tools/) (Apache 2.0).
- Icons: [Lucide](https://lucide.dev) (ISC).
