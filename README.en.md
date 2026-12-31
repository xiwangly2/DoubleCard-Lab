# DoubleCard Lab

[中文](README.md) · [Firmware builds](https://github.com/xiwangly2/DoubleCard-Lab/actions/workflows/firmware.yml) · [API guide in Chinese](idf/docs/remote-api-v1.md)

An ESP32-C3 gateway with two independent LTE modems. After the first setup, power and a working 2.4 GHz Wi-Fi network are enough for notifications. Receive and send SMS, check signal, select a SIM for outgoing messages, and manage forwarding rules in the local web console. Feishu defaults to plain text. Cards are optional for SMS and incoming calls. System notifications use text.

## Hardware

C3-AA / WiFi + dual 4G V1.0_261021, ESP32-C3 with 4 MiB flash and no PSRAM, two ML307A modems. Check the board and partition table first. Single-modem dual-SIM boards and ESP32-S3 are unsupported.

| Slot | UART | C3 TX | C3 RX | Enable |
| --- | --- | --- | --- | --- |
| SIM 1 | UART0 | GPIO6 | GPIO7 | GPIO10 |
| SIM 2 | UART1 | GPIO3 | GPIO4 | GPIO5 |

Supports incoming multipart SMS, call alerts, per-channel routing, persistent retries and local management. Outbound SMS is limited to one billable segment. No voice audio, MMS media or RCS. Binary SMS is skipped.

## First install

1. Sign in to GitHub and download the C3-AA artifact from the most recent successful main run under [Actions](https://github.com/xiwangly2/DoubleCard-Lab/actions/workflows/firmware.yml). Extract it and open a terminal there. Maintainers can also select Run workflow.
2. Insert SIMs with power off. Connect the board via a USB data cable and close serial monitors. Use Python 3.10+ and replace COM6 with the actual serial port.

   ```sh
   python -m pip install "esptool>=5,<6"
   python -m serial.tools.list_ports
   python install.py --check
   python install.py --port COM6 --install
   ```
3. Type FLASH to back up 4 MiB under DoubleCard-Backups in your home directory. Verify the backup and keep the same device connected. Type YES to write the firmware. Keep the backup private and offline. **Changing partitions overwrites previous system data. Keep the stock image. First installation requires USB.**
4. Read the DoubleCard-XXXX network name and temporary WPA2 password on USB. If you missed them, run `python install.py --port COM6` and press EN once. This mode only listens. The temporary password changes on restart.
5. Join the hotspot, stay connected even without Internet, and open [192.168.4.1](http://192.168.4.1/). Select Wi-Fi, choose a password for admin and optionally enter a Feishu webhook and signing secret. Select SMS or call events per SIM. Without a bot, records stay local. Verify who can see sensitive messages in the group.
6. Submit the form and note the address displayed after the board acquires an IP. It restarts in about 30 seconds. Join the configured network and sign in as admin at that address. If needed, try the displayed mDNS address or check the router. No computer is required afterward.
7. Check registration on both SIMs and use the notification test in the channel settings. Verify real receipt separately with a non-sensitive test SMS for each SIM. Channel tests and system notices use text even with cards enabled.

## Operation

- The wizard selects SMS from both SIMs by default. A configured bot also receives system notices. Additional channels and per-SIM rules are available from the console.
- SMS and calls share 28 persistent records. Confirmations are tracked per destination. Pending entries are protected. If no sector can be recycled, new records can be lost. An interrupted acknowledgement can cause duplicates. See the [API guide](idf/docs/remote-api-v1.md).
- Use a trusted LAN only. HTTP Basic grants access to messaging, modem control and saved configuration. Do not expose the management port publicly. Flash is unencrypted. Redact logs and screenshots. Never publish credentials, private messages or backups.
- When the existing layout includes dc_inbox, upload only `DoubleCard-ota.bin` from the firmware page. Check SHA256SUMS and keep a backup. Have USB available on older builds with missing partitions or an admin password shorter than 10 characters. The version suffix is a compatibility check, not a digital signature.

## Build

Activate ESP-IDF 6.1.1 with the ESP32-C3 toolchain. Dependencies are pinned in idf/dependencies.lock. No Wi-Fi credentials, SIMs, bot or GitHub Secrets are needed.

```sh
cd idf
idf.py -B build-lab '-DIDF_TARGET=esp32c3' '-DSDKCONFIG=build-lab/sdkconfig' '-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.dual' build
cd ..
python tools/package.py
python dist/install.py --check
```

Run `python tools/test.py` with Python, Node.js and a C11 compiler. On Windows, use a Visual Studio developer shell. Pushes to main, pull requests, v-prefixed tags and manual dispatch run tests, build the firmware and upload a verified 30-day artifact. No daily releases or automatic device updates.

## Verification and attribution

Earlier development builds passed dual-SIM reception, incoming call alerts, persistence, independent retries and Feishu text delivery on the C3-AA. The new setup hotspot, wizard, installer and on-device card mode still need a fresh board test. A synthetic card generated on a PC was accepted by Feishu. Host tests do not establish carrier compatibility.

Derived from [lism/sms_forwarding](https://github.com/lism/sms_forwarding/tree/06cd5c959db29f6e9faa2b9092e1a0bc230c4fee) and [chenxuuu/sms_forwarding](https://github.com/chenxuuu/sms_forwarding). See [LICENSE](LICENSE) and [third-party notices](THIRD_PARTY.md).
