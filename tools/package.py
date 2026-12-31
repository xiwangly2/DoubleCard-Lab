"""Create one flat, checksummed C3-AA serial and OTA bundle. No dumps, NVS or local configs."""
import hashlib
import json
import runpy
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
idf = ROOT/'idf'
build = idf/'build-lab'
out = ROOT/'dist'
result = runpy.run_path(str(idf/'tools/check_doublecard.py'))
version = result['version']
files = {
    'bootloader.bin':build/'bootloader/bootloader.bin',
    'partition-table.bin':build/'partition_table/partition-table.bin',
    'ota_data_initial.bin':build/'ota_data_initial.bin',
    'DoubleCard-ota.bin':build/'sms_forwarder.bin',
    'install.py':ROOT/'tools/install.py',
    'README.md':ROOT/'README.md',
    'README.en.md':ROOT/'README.en.md',
    'remote-api-v1.md':idf/'docs/remote-api-v1.md',
    'LICENSE':ROOT/'LICENSE',
    'THIRD_PARTY.md':ROOT/'THIRD_PARTY.md',
    'jsQR.LICENSE.txt':idf/'components/web/web/jsQR.LICENSE.txt',
}
out.mkdir(exist_ok=True)
if {p.name for p in out.iterdir()} - set(files) - {'SHA256SUMS','manifest.json'}:
    raise SystemExit('Unknown file under dist. Use a clean output directory.')
for name,src in files.items():
    if src.is_symlink() or (out/name).is_symlink(): raise SystemExit('Unexpected symlink')
    shutil.copyfile(src,out/name)
manifest={'target':'esp32c3','board':'C3-AA','version':version,'flash_bytes':4194304,
          'serial':{'0x0':'bootloader.bin','0x8000':'partition-table.bin',
                    '0x10000':'ota_data_initial.bin','0x20000':'DoubleCard-ota.bin'},
          'ota':'DoubleCard-ota.bin','inbox_partition':'0x12000'}
(out/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n',encoding='ascii')
names = sorted([*files,'manifest.json'])
(out/'SHA256SUMS').write_text(''.join(hashlib.sha256((out/name).read_bytes()).hexdigest()+'  '+name+'\n'
                                     for name in names),encoding='ascii')
