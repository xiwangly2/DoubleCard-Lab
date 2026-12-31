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

### [Download the standalone installer](https://github.com/xiwangly2/DoubleCard-Lab/releases/latest/download/DoubleCard-offline.html)

Save DoubleCard-offline.html to your computer and open it in desktop Chrome or Edge. All scripts and firmware are embedded. No network, local server or Python is required for flashing. Do not use an in-app preview. Verify the download against SHA256SUMS.

### [Install in your browser](https://ghio.xiwangly.com/DoubleCard-Lab/)

1. Open the offline file or HTTPS site in desktop Chrome or Edge. Use a USB data cable and close serial monitors. Neither Python nor a GitHub account is needed.
2. Select the onboard USB JTAG/Serial port. Download mode pauses the gateway. Confirm the C3-AA board visually. USB identifies the chip, not the board wiring.
3. Read and save the private 4 MiB backup locally. Confirm to write the four verified segments. OTA selection is reset, with no full-chip erase. Different layouts may lose data.
4. Wait for the DoubleCard-XXXX hotspot name and temporary WPA2 password. If needed, choose the read-only option and tap EN. The page recognizes setup, recovery and network status lines only.
5. Scan the first QR code to join the hotspot. If the captive portal does not open automatically, scan the second code or visit [192.168.4.1](http://192.168.4.1/). Choose Wi-Fi and an admin password. Feishu is optional. Check the group membership and select events per SIM before enabling notifications.
6. Save the displayed LAN address and the separate recovery password. After about 30 seconds, reconnect to the same router, sign in and check both SIMs. Normal operation requires no PC.

The wizard and recovery page scan nearby networks every 15 seconds until selection. Select an open, WPA2, mixed WPA2/WPA3 or WPA3 personal network, or enter a hidden SSID. Enterprise, WEP and OWE networks are unsupported. Captive portal detection depends on the phone. Both QR codes are generated locally.

### Saved networks and SIM alerts

In Device → Change Wi-Fi, save up to four networks. The previous router remains first after upgrade. Add your phone hotspot as a backup and use the trial button to test it. DHCP enables failover after about 12 seconds without an address. On a backup network the device checks for higher-priority networks every 30 seconds. Two consecutive compatible observations at −75 dBm or better trigger a return. Automatic roaming skips open targets. Successful manual recovery promotes the selected network.

SIM status notifications distinguish confirmed card detection changes, locked or faulty cards, and a readable card without network service. Missing SIM reports can also indicate poor contact. Signal quality alone cannot prove removal. Offline status changes are coalesced in memory per slot. See the [API notes](idf/docs/remote-api-v1.md).

### Buttons and recovery without a computer

During normal operation, tapping BOOT has no effect. Hold BOOT for about 5 seconds to start recovery. When booting without a router, wait about 30 seconds before holding the button. RESET (EN) restarts the controller and retains saved configuration and inbox records. Holding BOOT while tapping RESET selects download mode. Release BOOT and tap RESET to resume normal startup. Keep hands off both buttons during a write.

Save the 16-character recovery password from the setup success screen or Device → Change Wi-Fi in a password manager before moving. The USB tool can save a private QR image during recovery. The 12-character setup key expires on restart. With only a phone, join the recovery hotspot using the saved password.

If you lost it, hold BOOT for at least 10 seconds on an already configured board. Join the newly advertised DoubleCard-Help-XXXX Enhanced Open network and sign in at [192.168.4.1](http://192.168.4.1/) with the admin credentials. Submit the new router details within 150 seconds. The recovery window lasts up to 3 minutes, accepts one station and closes within 30 seconds of success. Five failed logins lock the session. Normal HTTP management and API access pause during this window, including on the LAN.

[OWE](https://www.rfc-editor.org/rfc/rfc8110.html#section-7) encrypts the radio link without authenticating the access point. The page uses HTTP. Use this feature only in a trusted environment. Avoid plain open networks and suspicious duplicates. For older phones, hold BOOT for 5–6 seconds and release to use WPA2 recovery. You can also recreate the previous 2.4 GHz network temporarily or use the USB reader. Automatic recovery always uses WPA2.

### Network changes

The gateway retries the saved Wi-Fi while SMS intake continues. Without a station IP for about 10 minutes it opens a protected recovery AP for up to 15 minutes. Automatic mode closes when the network recovers and retries after another 10 minutes offline. Losing only Internet connectivity does not directly trigger recovery.

Use Device → Change Wi-Fi or hold BOOT for 5 seconds after normal startup. Holding BOOT during power-up enters bootloader mode. The USB read-only tool can show the recovery password when BOOT is held after startup. Join the hotspot, sign in at [192.168.4.1](http://192.168.4.1/) with existing admin credentials, and enter the new Wi-Fi details. A successful DHCP lease commits the new network. On failure, the previous credentials are retained. The inbox and forwarding rules are preserved. Older builds lack this feature.

### Optional CLI

Extract the C3-AA ZIP from [Releases](https://github.com/xiwangly2/DoubleCard-Lab/releases/latest). With Python 3.10+ replace PORT in the following commands. Type FLASH to back up the device to DoubleCard-Backups under your home directory, verify the backup and keep the same board connected before confirming YES to write.

```sh
python -m pip install "esptool>=5,<6"
python -m serial.tools.list_ports
python install.py --check
python install.py --port PORT --install
```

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

Run `python tools/test.py` with Python, Node.js and a C11 compiler. On Windows, use a Visual Studio developer shell. Pushes to main, pull requests, v-prefixed tags and manual dispatch run tests, build the firmware and upload a verified 30-day artifact. Successful main builds publish Releases and Pages. Version tags also publish Releases. Pull requests only build and test. No automatic device updates.

## Verification and attribution

Earlier development builds passed dual-SIM reception, incoming call alerts, persistence, independent retries and Feishu text delivery on the C3-AA. The setup hotspot, wizard, Wi-Fi recovery, browser installer and card mode still require physical device testing. A synthetic card generated on a PC was accepted by Feishu. Host tests do not establish carrier compatibility.

Derived from [lism/sms_forwarding](https://github.com/lism/sms_forwarding/tree/06cd5c959db29f6e9faa2b9092e1a0bc230c4fee) and [chenxuuu/sms_forwarding](https://github.com/chenxuuu/sms_forwarding). See [LICENSE](LICENSE) and [third-party notices](THIRD_PARTY.md).
