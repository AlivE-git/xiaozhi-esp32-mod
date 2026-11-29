# Seeed XIAO ESP32-S3 Plus

Xiaozhi voice assistant on a Seeed Studio XIAO ESP32-S3 Plus. This board is a
straight copy of [bread-compact-wifi](../../bread-compact-wifi/): identical
wiring, buttons, OLED and audio path, only the board identity differs.

- Board type reported by the firmware: `xiao-esp32s3-plus`
- Manufacturer: `seeed`
- Target: `esp32s3`
- Flash: 16 MB, partition table `partitions/v2/16m.csv` (project default,
  inherited from `sdkconfig.defaults`)

## Hardware

| Function | GPIO | Pad | Note |
| --- | --- | --- | --- |
| I2S MCLK | 8 | D9 | |
| I2S BCLK | 12 | D18 | |
| I2S WS | 11 | D19 | |
| I2S DIN (ES8311 ADC to ESP32) | 7 | D8 | |
| I2S DOUT (ESP32 to ES8311 DAC) | 44 | D7 | U0RXD, so UART0 receive is lost; the USB-CDC console is unaffected |
| ES8311 I2C SDA / SCL (port 1) | 9 / 13 | D10 / D17 | swapped (SDA13 / SCL9) gives no ACK at 0x18 |
| ES8311 PA enable | 4 | D3 | |
| OLED I2C SDA / SCL (port 0) | 6 / 5 | D5 / D4 | |
| Boot button | 0 | BOOT | |
| Volume up / down / select buttons | 42 / 10 / 41 | D15 / D16 / D14 | GPIO10 is ADC_BAT on this board (battery divider) |
| Status LED | 2 | D1 | the onboard USER_LED is GPIO21, not this pad |

D11 to D19 are the extra half-hole pads between the castellated pins, not the 14
header holes: D11 to D16 run down the left edge between D0 and D6, D17 to D19 down
the right edge between D7 and D10. GPIO33 to GPIO37 are taken by the internal PSRAM
and GPIO19/20 by USB, so they are not available. Only GPIO0 is a strapping pin here.

The OLED type is selected in `menuconfig` (SSD1306 128x32 by default, SSD1306
128x64 or SH1106 128x64 are also supported).

## Build

```sh
python scripts/build.py seeed/xiao-esp32s3-plus --name xiao-esp32s3-plus
```

Variant `xiao-esp32s3-plus-128x64` builds the same firmware for a 128x64
SSD1306 panel; use the Kconfig OLED type entry when building with `idf.py`
directly.

## Notes

- Audio runs on a single duplex I2S bus with an external ES8311 codec. The codec
  control bus is separate from the OLED bus: the OLED uses I2C port 0 (GPIO6/5),
  the ES8311 uses port 1 on the pins from `AUDIO_CODEC_I2C_SDA_PIN` / `_SCL_PIN`
  in [config.h](config.h) (GPIO9 / GPIO13 at the moment), so `AUDIO_CODEC_I2C_NUM`
  must match that port. Keep SDA and SCL in the order above: with the pair swapped
  the codec never answers and both sound paths stay dead, even though the lines
  still idle high - the internal pull-ups read 1 with no device attached at all,
  so a high line proves nothing.
- Pull-ups: the module already carries R1/R2 (marked `472`, 4.7 kOhm) from SDA and
  SCL to its own 3V3. The driver additionally enables the ESP32 internal pull-ups
  (~45 kOhm), which is enough on short leads; extra external 4.7 kOhm resistors to
  **3V3** only help on long flying wires. Never pull SDA/SCL to `VCC` (5V): the
  codec's pins are not 5V tolerant.
- `AUDIO_CODEC_ES8311_ADDR` is the **8-bit** address; `esp_codec_dev` shifts it
  right by one before use. So `0x30` talks to 7-bit `0x18` (CE tied low), `0x32`
  talks to `0x19` (CE tied high), and `0x31` shifts to `0x18` as well - it is the
  read address of the same device, so swapping 0x30 for 0x31 changes nothing on the
  wire. The `Fail to write to dev %x` log prints this value unshifted.
- The ES8311+NS4150B module has two separate supply pins: `3V3` powers the codec
  and `VCC` (5V recommended) powers the NS4150B amplifier. They are not aliases
  and both must be wired; `PA EN` enables the amplifier and belongs on
  `AUDIO_CODEC_PA_PIN`.
- On these 10-pin modules the `DI`/`DO` silkscreen is commonly swapped relative to
  the datasheet: the pin labelled `DI` is ES8311 `ASDOUT` (codec → ESP `DIN`) and
  `DO` is `DSDIN` (ESP `DOUT` → codec). If I2C answers but capture/playback stay
  silent, swap those two wires first.
- The codec is clocked from its `MCLK` pin on GPIO8/D9 (`AUDIO_I2S_GPIO_MCLK`), always;
  `AUDIO_MCLK_DRIVE_CAP` selects the drive strength of that output (0 weakest, 3 default). On
  boot the board logs the MCLK frequency the codec expects.
- These modules ship with a 100 nF capacitor from `MCLK` to GND. For a 6.144 MHz clock that is
  a short: the pin only wobbles around mid-rail, so a multimeter still reads a plausible
  ~1.6 V while the codec gets no usable clock - both playback and capture stay silent, and
  every I2C access starts failing once the clocks run. Replacing that capacitor with 22 pF
  fixes it outright; the series resistor often suggested for MCLK is not needed here.
- Echo cancellation uses the codec's own DAC as the AEC reference. `config.json` sets
  `CONFIG_USE_DEVICE_AEC`, the codec is then built with a capture reference and captures two
  channels: the microphone and the DAC output, which esp_codec_dev programs into register `0x44`
  (`0x58` = ADC + DACR). The second I2S RX slot therefore already carries the played signal, with
  no extra wiring, and playback is duplicated into both TX slots so that reference is not silent.
  Without the flag the codec captures one channel, as before.
- The board uses 16 MB flash. Override `CONFIG_ESPTOOLPY_FLASHSIZE_*` and
  `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME` in `sdkconfig_append` if your module
  has a smaller flash chip.
