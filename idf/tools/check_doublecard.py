"""Validate the local dual-SIM artifact without connecting to a board."""
import hashlib
import re
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build-lab'


def check(ok, why):
    if not ok:
        raise SystemExit(why)


config = (OUT / 'sdkconfig').read_text(encoding='utf8').splitlines()
for key in ['IDF_TARGET="esp32c3"', 'SMSF_BOARD_DUAL_ML307A=y', 'ESP_BROWNOUT_DET=y',
            'ESPTOOLPY_FLASHSIZE_4MB=y', 'ESP_CONSOLE_USB_SERIAL_JTAG=y',
            'BOOTLOADER_APP_ROLLBACK_ENABLE=y', 'WIFI_SSID=""', 'WIFI_PASSWORD=""',
            'ESP_WIFI_ENABLE_WPA3_OWE_SOFTAP=y', 'MBEDTLS_CERTIFICATE_BUNDLE=y']:
    check('CONFIG_' + key in config, 'Invalid/missing option: ' + key.split('=')[0])

layout = (OUT / 'partition_table/partition-table.bin').read_bytes()
parts = {}
for i in range(0, len(layout), 32):
    magic, kind, sub, off, size, name = struct.unpack_from('<HBBII16s', layout, i)
    if magic != 0x50AA:
        break
    parts[name.rstrip(b'\0').decode('ascii')] = (kind, sub, off, size)
check(parts == {
    'nvs': (1, 2, 0x9000, 0x6000), 'phy_init': (1, 1, 0xf000, 0x1000),
    'otadata': (1, 0, 0x10000, 0x2000), 'dc_inbox': (1, 64, 0x12000, 0xe000),
    'app0': (0, 16, 0x20000, 0x1f0000),
    'app1': (0, 17, 0x210000, 0x1f0000)
}, 'Unexpected partition table')
image = (OUT / 'sms_forwarder.bin').read_bytes()
check(image[0] == 233 and image[12:14] == b'\x05\0', 'Expected ESP32-C3 app')
check(len(image) <= parts['app0'][3], 'OTA size overflow')
check(image[0x50:0x70].split(b'\0')[0] == b'sms_forwarder', 'Bad project name')
version = image[0x30:0x50].split(b'\0')[0].decode('ascii')
check(re.fullmatch(r'\d{8}\.\d{4}-dc2', version), 'Unexpected version')
check(image[23] and hashlib.sha256(image[:-32]).digest() == image[-32:], 'Bad ESP image hash')
page = (ROOT / 'components/web/web/index.html').read_bytes()
check(page in image, 'Embedded Web UI is stale')
check(b'api.github.com/repos/' not in page and b'cfg.web_pass' not in page,
      'Unexpected release feed or password round trip')
check(b'DoubleCard Lab' in page and b'm.received' in page and b'm.calls' in page,
      'Missing dual status UI')
for page_path in ['net/setup.html','net/networks.js','web/web/network.html']:
    check((ROOT/'components'/page_path).read_bytes() in image, 'Embedded portal is stale')
print(version, len(image), 'bytes', hashlib.sha256(image).hexdigest())
