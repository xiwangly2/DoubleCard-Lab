"""C3-AA first install and setup helper. Never collects admin, Wi-Fi or bot credentials."""
from pathlib import Path
from datetime import datetime
import argparse
import hashlib
import re
import subprocess
import sys
import time

DIR = Path(__file__).resolve().parent
SEGMENTS = [("0x0", "bootloader.bin"), ("0x8000", "partition-table.bin"),
            ("0x10000", "ota_data_initial.bin"), ("0x20000", "DoubleCard-ota.bin")]


def verify():
    lines = (DIR / 'SHA256SUMS').read_text(encoding='ascii').splitlines()
    checks = dict(line.split('  ', 1)[::-1] for line in lines)
    for _, name in SEGMENTS:
        blob = (DIR/name).read_bytes()
        if hashlib.sha256(blob).hexdigest() != checks[name]:
            raise SystemExit('Checksum mismatch: ' + name)
    app = (DIR/SEGMENTS[-1][1]).read_bytes()
    if app[:1]!=b'\xe9' or app[12:14]!=b'\x05\x00' or not re.fullmatch(
            rb'\d{8}\.\d{4}-dc2',app[48:80].split(b'\0')[0]):
        raise SystemExit('Wrong firmware family')
    print('OK', app[48:80].split(b'\0')[0].decode())


def install(port):
    verify()
    if input("Only for C3-AA (4 MB, dual ML307A). Installation overwrites firmware. Type FLASH to continue: ").strip() != 'FLASH':
        raise SystemExit('Cancelled')
    tool = [sys.executable, '-m', 'esptool', '--chip','esp32c3','--port',port,'--baud','460800']
    vault = Path.home()/'DoubleCard-Backups'
    vault.mkdir(mode=0o700,parents=True,exist_ok=True)
    folder = vault/datetime.now().strftime('%Y%m%d-%H%M%S')
    folder.mkdir(mode=0o700)
    backup = folder/'pre-install.bin'
    subprocess.run(tool+['read-flash','0x0','0x400000',str(backup)],check=True)
    if backup.stat().st_size != 4194304:
        raise SystemExit('Incomplete backup. Installation cancelled.')
    (folder/'SHA256SUMS').write_text(hashlib.sha256(backup.read_bytes()).hexdigest()+'  pre-install.bin\n',encoding='ascii')
    print('Private backup (do not share):',backup)
    if input('Keep this same board connected. Type YES to write four segments: ').strip()!='YES':
        raise SystemExit('Backup only')
    pairs = [item for address,name in SEGMENTS for item in (address,str(DIR/name))]
    subprocess.run(tool+['write-flash','--flash-mode','dio','--flash-freq','80m','--flash-size','4MB',*pairs],check=True)


def listen(port):
    import serial
    print('Waiting for the setup hotspot. If needed press EN once. Do not share the temporary password.')
    device = serial.Serial(port=None, baudrate=115200,timeout=.6)
    device.dtr = device.rts = False
    device.port = port
    device.open()
    with device:
        deadline = time.monotonic()+120
        while time.monotonic() < deadline:
            match = re.search(rb'DC_SETUP (DoubleCard-[0-9A-F]{4}) ([A-Z2-9]{12}) (http://192\.168\.4\.1/)',device.readline(2048))
            if match:
                print('Wi-Fi: %s\nTemporary password: %s\nSetup: %s' % tuple(x.decode('ascii') for x in match.groups()))
                return
    raise SystemExit('No setup line. Already configured devices do not open a hotspot.')


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port',help='Explicit C3 serial port, e.g. COM6 or /dev/ttyACM0')
    mode=parser.add_mutually_exclusive_group()
    mode.add_argument('--install',action='store_true',help='Back up, confirm, then write the serial bundle')
    mode.add_argument('--check',action='store_true',help='Validate the bundle without opening a serial port')
    args=parser.parse_args()
    if args.check:
        verify()
    else:
        if not args.port:
            parser.error('--port is required for hardware access')
        if args.install:
            install(args.port)
        listen(args.port)
