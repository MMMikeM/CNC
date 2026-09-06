# WiFi via ESP-AT

grblHAL on the Scylla talks to the on-board ESP32 module through USART2 (PA2/PA3)
using Espressif's ESP-AT command firmware and the grblHAL ESP-AT plugin
(`plugins/esp_at.c`, enabled by `-D ESP_AT_ENABLE=1` in `firmware/stronghold.ini`).
The result is a raw telnet server on the module that senders connect to. There is
no WebUI or HTTP on this path.

Do this only after the machine runs correctly over USB. USB stays the primary link.

## 1. Firmware for the ESP32 module

The module currently runs the RRF DuetWiFiServer image. It needs Espressif's
ESP-AT firmware, and a customised one: stock ESP-AT for the ESP32-WROOM-32 puts the
AT command port on UART1 (GPIO16/17), but the Scylla only wires the module's UART0
(GPIO1 TX, GPIO3 RX) to the STM32. The grblHAL maintainer reports
ESP32-WROOM-32-AT v3.4.0.0 working on this hardware after moving AT to UART0
(grblHAL/core discussion #675).

1. Download the ESP32-WROOM-32 ESP-AT release zip from the ESP-AT GitHub releases
   (v3.4.0.0 or later; check the release notes still list WROOM-32).
2. Clone `espressif/esp-at` for `tools/at.py` and run, from the unpacked release
   directory:

   ```
   python3 at.py modify_bin --tx_pin 1 --rx_pin 3 --cts_pin -1 --rts_pin -1 --input factory/factory_WROOM-32.bin
   ```

   This follows "How to set AT port pins" in the ESP-AT user guide; it writes a
   combined image (`target.bin`) with the AT port on UART0 and flow control off.
   Read `at.py --help` first, the option names have moved between releases.

## 2. Flash it through the Scylla

grblHAL bridges USB to the module's UART and drives the module's EN and IO0 from
DTR and RTS the way esptool expects (core `stream_passthru.c`; the pins are
`COPROC_RESET` PE10 and `COPROC_BOOT0` PE9 in the board map).

1. Connect over USB and send `$PTRGH`. The board answers "Entering passthru mode"
   and restarts into passthrough; the module is held in reset until esptool opens
   the port.
2. Flash the combined image at offset 0 (keep 115200 baud, the bridge runs at that
   rate):

   ```
   brew install esptool
   esptool.py --chip esp32 --port /dev/cu.usbmodem* --baud 115200 write_flash 0x0 target.bin
   ```

3. Press RESET on the Scylla (or power-cycle) to leave passthrough mode.

## 3. Configure

Settings live in the ESP-AT plugin. `$help networking` lists them all.

```
$73=1               ; WiFi mode: 1 = station (join the house network), 2 = access point
$74=<ssid>
$75=<password>
$320=stronghold     ; hostname
$321=1              ; IP mode: 1 = DHCP, 0 = static ($322 IP, $323 gateway, $324 netmask)
$325=23             ; telnet port
```

Reboot (`$RST` is not needed, a power-cycle or the RESET button is). At boot the
plugin resets the module, configures it with AT commands and prints `[IP:...]`.

Connect gSender with connection type Ethernet, address `<ip>:23`.

## Known limits

- Telnet only. Station mode is reported slower than access-point mode.
- The house WiFi problem noted on 2026-09-01 (the board joined the 2.4 GHz AP but the
  Mac on 5 GHz got no ARP reply) is a network issue and will not change with firmware.
  Access-point mode (`$73=2`, `$76`/`$77` for the AP SSID/password) sidesteps it.
- While the module still runs the RRF image, the plugin gets no AT replies at boot,
  reports that, and WiFi stays off. Everything else works.
