# Third-party notices

- [chenxuuu/sms_forwarding](https://github.com/chenxuuu/sms_forwarding) and the [dual-modem changes by lism](https://github.com/lism/sms_forwarding/tree/06cd5c959db29f6e9faa2b9092e1a0bc230c4fee) form the ESP-IDF base. The original MIT notice is in LICENSE. DoubleCard Lab modifies provisioning, forwarding, storage, the Web UI, API, OTA checks, tests and packaging.
- [jsQR 1.4.0](https://github.com/cozmo/jsQR) is embedded in the Web UI under Apache-2.0. Its license appears in the embedded page, in idf/components/web/web/jsQR.LICENSE.txt and as jsQR.LICENSE.txt in the firmware bundle.
- [ESP-IDF](https://github.com/espressif/esp-idf/tree/v6.1.1) and [Espressif mDNS](https://components.espressif.com/components/espressif/mdns) are external build dependencies. Refer to the upstream licenses for individual components and Espressif libraries. The bundled Apache-2.0 text is also provided in jsQR.LICENSE.txt.
- The eSIM user interface acknowledges [lpac](https://github.com/estkme-group/lpac) and [euicc-go](https://github.com/damonto/euicc-go) as references. No external PC eSIM tools, vendor firmware dumps or Android application assets are distributed here.
- [SmsForwarder](https://github.com/pppscn/SmsForwarder) inspired the Feishu card layout. The card JSON is generated locally by DoubleCard Lab.
- The browser installer bundles [Espressif esptool-js](https://github.com/espressif/esptool-js), esp-flasher-stub, pako and atob-lite. Their pinned dependencies are listed in site/package-lock.json. The deployed site includes the license texts in licenses.txt.
- Pairing QR images use [qrcode-generator](https://github.com/kazuhikoarase/qrcode-generator) (MIT). See site/qrcode.LICENSE. QR generation stays in the browser.
