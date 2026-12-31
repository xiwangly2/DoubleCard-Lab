"""Host tests with no network, real SIMs or external messaging."""
from pathlib import Path
from tempfile import TemporaryDirectory
import json
import os
import subprocess as sp

ROOT = Path(__file__).resolve().parents[1]
IDF = ROOT / "idf"
C = IDF / "components"
TESTS = IDF / "tools"
WIN = os.name == 'nt'


def run(*args, **kw):
    return sp.run(args, check=True, **kw)


def test(tmp):
    (tmp / 'freertos').mkdir()
    for name in ['esp_timer.h','freertos/FreeRTOS.h','freertos/semphr.h']:
        (tmp/name).write_text('#pragma once\n')
    (tmp/'sdkconfig.h').write_text('#define CONFIG_SMSF_BOARD_DUAL_ML307A 1\n')
    inc = [tmp, C/'core/include', C/'net/src', C/'net/include', C/'modem/include', C/'notify/src']
    for name in ['setup','recovery','auto','inbox','sms_limits','feishu_card']:
        binary = tmp / (name + ('.exe' if WIN else ''))
        sources = [TESTS/('test_'+name+'.c')]
        if name=='feishu_card':
            sources += [C/'core/src/sbuf.c', C/'core/src/json_escape.c']
        if WIN:
            (tmp/'compat.h').write_text('#define __attribute__(x)\n')
            run('cl','/nologo','/utf-8','/std:c11','/D_CRT_SECURE_NO_WARNINGS',
                '/FIcompat.h',*['/I'+str(x) for x in inc],'/Fe'+str(binary),*sources,cwd=tmp)
        else:
            run(os.environ.get('CC','cc'),'-std=c11','-Wall','-Werror=implicit-function-declaration',
                *['-I'+str(x) for x in inc],*sources,'-o',binary,cwd=tmp)
        if name!='feishu_card':
            run(binary,cwd=tmp)
            continue
        output=run(binary,'26/12/31 12:00:00',stdout=sp.PIPE,cwd=tmp).stdout.decode('utf-8')
        sms,call,escaped,long_sms=[json.loads(x)['card'] for x in output.splitlines()]
        assert sms['header']['title']['content'].endswith('SIM 1')
        assert 'SIM 2' in call['header']['title']['content'] and '000000001234' not in output
        assert escaped['elements'][0]['fields'][1]['text']['tag']=='plain_text'
        assert '🌲' in escaped['elements'][1]['text']['content']
        assert len(long_sms['elements'][1]['text']['content'])==1599
        print('PASS Feishu card layout, masked number and escaping')
    run('node',TESTS/'test_doublecard.cjs')
    run('node',TESTS/'test_setup.cjs')
    run('node',TESTS/'test_networks.cjs')
    run('node',TESTS/'test_profiles.cjs')


if __name__=='__main__':
    with TemporaryDirectory() as d:
        test(Path(d))
