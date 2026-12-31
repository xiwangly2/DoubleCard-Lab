import test from 'node:test';
import assert from 'node:assert/strict';
import {readFile} from 'node:fs/promises';
import {segments,sha256,identify,backup,install,getFirmware,hasLabLayout,readBootLine,FLASH_SIZE} from '../protocol.js';

const load = async path=>new Uint8Array(await readFile(new URL('../../dist/'+path.split('/').pop(),import.meta.url)));
const {version}=JSON.parse(await readFile(new URL('../../dist/manifest.json',import.meta.url)));
const bundle={version,files:await Promise.all(segments.map(async ([name,address])=>{
  const data=await load(name);
  return {name,address,size:data.length,sha256:await sha256(data)};
}))};
const device=()=>({chip:{CHIP_NAME:'ESP32-C3'},detectChip:async()=>{},runStub:async()=>{},
  getSecurityInfo:async()=>({flashCryptCnt:0,parsedFlags:{}}), IS_STUB:true,canVerifyWrittenFlashMd5:()=>true,
  detectFlashSize:async()=>'4MB'});

test('accept only a supported chip with read/write verification',async()=>{
  await identify(device());
  for(const override of [{chip:{CHIP_NAME:'ESP32-S3'}},{secureDownloadMode:true},
    {getSecurityInfo:async()=>({flashCryptCnt:1,parsedFlags:{}})},
    {getSecurityInfo:async()=>({flashCryptCnt:0,parsedFlags:{SECURE_BOOT_EN:true}})},
    {detectFlashSize:async()=>'8MB'},{canVerifyWrittenFlashMd5:()=>false}]){
    await assert.rejects(identify({...device(),...override}));
  }
});

test('back up 4 MiB before flashing and reject short reads',async()=>{
  let next=0,done=0;
  const image=await backup({readFlash:async(offset,n,progress)=>{
    assert.equal(offset,next);next+=n;progress(null,n,n);
    return new Uint8Array(n).fill(offset/(256*1024));
  }},n=>done=n);
  assert.equal(image.length,FLASH_SIZE);assert.equal(done,FLASH_SIZE);assert.equal(image.at(-1),15);
  await assert.rejects(backup({readFlash:async()=>new Uint8Array(50)},()=>{}));
});

test('verified package only, no erase-all, preserve NVS and inbox',async()=>{
  let calls=0,done=0;
  const stub={writeFlash:async opts=>{
    calls++; assert.equal(opts.eraseAll,false);assert.equal(opts.compress,true);
    assert.deepEqual(opts.fileArray.map(f=>f.address),[0,0x8000,0x10000,0x20000]);
    opts.fileArray.forEach((f,i)=>opts.reportProgress(i,f.data.length,f.data.length));
  }};
  const files=await getFirmware(bundle,load);
  const original=new Uint8Array(FLASH_SIZE);
  assert.equal(hasLabLayout(original,files),false);
  original.set(files[1].data,0x8000);assert(hasLabLayout(original,files));
  await assert.rejects(install(stub,files,version,false,()=>{}));
  await install(stub,files,version,true,n=>done=n);
  assert.equal(done,files.reduce((a,b)=>a+b.data.length,0));
  files[3].data[2048]^=1;
  await assert.rejects(install(stub,files,version,true,()=>{}));
  files[0].address=0x9000;
  await assert.rejects(install(stub,files,version,true,()=>{}));
  assert.equal(calls,1);
  await assert.rejects(getFirmware(bundle,async path=>(await load(path)).slice(1)));
});

test('serial status is allowlisted, never show arbitrary logs',()=>{
  assert.equal(readBootLine('DC_SETUP DoubleCard-FFFF ABCDEFGH2345 http://192.168.4.1/\r').mode,'SETUP');
  assert.equal(readBootLine('DC_RESCUE DoubleCard-1CDF ABCDEFGH23456789 http://192.168.4.1/').mode,'RESCUE');
  assert.equal(readBootLine('DC_READY http://192.0.2.37/').ip,'192.0.2.37');
  for(const line of ['raw private text','SMS DC_READY http://192.0.2.1/', 'DC_READY http://0.0.0.0/', 'DC_READY http://192.0.2.023/',
    'SMS 已切换 Wi-Fi，管理地址 http://192.0.2.15/', 'DC_RESCUE DoubleCard-FFFF ABCDEFGH2345 http://192.168.4.1/',
    'DC_READY http://example.com/','DC_READY http://1000.800.0.1/','http://192.0.2.99']) assert(!readBootLine(line));
});
