export const FLASH_SIZE=4*1024*1024;
export const segments=[
  ['bootloader.bin',0,0x8000],['partition-table.bin',0x8000,0x9000],
  ['ota_data_initial.bin',0x10000,0x12000],['DoubleCard-ota.bin',0x20000,0x210000]
];
export const sha256=async data=>Array.from(new Uint8Array(await crypto.subtle.digest('SHA-256',data)),n=>n.toString(16).padStart(2,'0')).join('');
export class UserError extends Error {}
const expect=(ok,msg)=>{ if(!ok) throw new UserError(msg); };
const text=(data,at,len)=>new TextDecoder().decode(data.subarray(at,at+len)).split('\0')[0];

export function validateParts(files,version){
  expect(files.length===segments.length,'固件文件不完整');
  for(const [i,[name,start,end]] of segments.entries()){
    const f=files[i];
    expect(f.name===name && f.address===start && f.data instanceof Uint8Array &&
      f.data.length>0 && start+Math.ceil(f.data.length/4096)*4096<=end,'固件写入范围不正确');
  }
  const [boot,layout,init,app]=files.map(f=>f.data);
  for(const img of [boot,app]) expect(img[0]===0xe9 && img[12]===5 && img[13]===0,'芯片型号不匹配');
  expect(text(app,48,32)===version && text(app,80,32)==='sms_forwarder' && /^\d{8}\.\d{4}-dc2$/.test(version),'应用版本不匹配');
  expect(init.length===8192 && init.every(b=>b===255),'OTA 初始化数据异常');
  const partitions=[['nvs',0x9000,0x6000],['phy_init',0xf000,0x1000],['otadata',0x10000,8192],
    ['dc_inbox',0x12000,0xe000],['app0',0x20000,0x1f0000],['app1',0x210000,0x1f0000]];
  expect(layout.length===3072,'分区表长度不正确');
  const v=new DataView(layout.buffer,layout.byteOffset,layout.byteLength);
  for(const [i,[label,offset,len]] of partitions.entries()){
    const p=i*32;
    expect(v.getUint16(p,true)===0x50aa && text(layout,p+12,16)===label &&
      v.getUint32(p+4,true)===offset && v.getUint32(p+8,true)===len,'分区表不匹配');
  }
}
export async function getFirmware(bundle,read){
  const files=[];
  for(const f of bundle.files){
    const bytes=await read('./firmware/'+bundle.version+'/'+f.name);
    expect(bytes.length===f.size && await sha256(bytes)===f.sha256,'固件校验失败，请刷新页面后重试');
    files.push({...f,data:bytes});
  }
  validateParts(files,bundle.version);
  return files;
}
export async function identify(loader) {
  await loader.detectChip('default_reset',4);
  expect(loader.chip?.CHIP_NAME==='ESP32-C3','仅支持 ESP32-C3，请检查选中的设备');
  const info=await loader.getSecurityInfo();
  expect(info?.parsedFlags && Number.isInteger(info.flashCryptCnt) && !loader.secureDownloadMode &&
    !info.parsedFlags.SECURE_BOOT_EN && !info.parsedFlags.SECURE_DOWNLOAD_ENABLE &&
    info.flashCryptCnt===0,'设备使用了安全启动、加密或受保护下载设置，已停止。');
  await loader.chip.postConnect?.(loader);
  await loader.runStub();
  expect(await loader.detectFlashSize()==='4MB','仅支持 4 MiB Flash 版本');
  expect(loader.IS_STUB && loader.canVerifyWrittenFlashMd5(),'无法进行写入校验，已停止');
}
export async function backup(loader,progress) {
  const result=new Uint8Array(FLASH_SIZE);
  const n=256*1024;
  for(let off=0;off<FLASH_SIZE;off+=n) {
    const part=await loader.readFlash(off,n,(_,r)=>progress(off+r,FLASH_SIZE));
    expect(part?.length===n,'备份读取不完整，请重新连接');
    result.set(part,off);
  }
  return result;
}
export function hasLabLayout(image,files){
  return files[1].data.every((b,i)=>image[0x8000+i]===b);
}
export async function install(loader,files,version,confirmed,progress){
  expect(confirmed,'请先保存备份并确认型号');
  validateParts(files,version);
  for (const f of files) expect(await sha256(f.data)===f.sha256,'固件已改变，请刷新重试');
  const total=files.reduce((n,f)=>n+f.data.length,0);
  const before=files.map((_,i)=>files.slice(0,i).reduce((n,f)=>n+f.data.length,0));
  await loader.writeFlash({fileArray:files.map(({data,address})=>({data,address})),
    flashSize:'4MB',flashFreq:'80m',flashMode:'dio',eraseAll:false,compress:true,
    reportProgress:(i,w)=>progress(before[i]+w,total,i)});
}
export function readBootLine(line){
  const text=line.trim();
  const help=text.match(/^DC_HELP (DoubleCard-Help-[0-9A-F]{4}) http:\/\/192\.168\.4\.1\/$/);
  if(help)return {mode:'HELP',ssid:help[1]};
  const ap=text.match(/^DC_(SETUP|RESCUE) (DoubleCard-[0-9A-F]{4}) ([A-Z2-9]{12}|[A-Z2-9]{16}) http:\/\/192\.168\.4\.1\/$/);
  if(ap && ap[3].length===(ap[1]==='SETUP'?12:16))return {mode:ap[1],ssid:ap[2],key:ap[3]};
  if(/^rst:0x[0-9a-f]+(?:\s|\(|,|$)/i.test(text))return {mode:'RESTART'};
  if(text==='已关闭换网热点')return {mode:'CLOSED'};
  const ready=text.match(/^(DC_READY|首次设置完成，管理地址|已切换 Wi-Fi，管理地址) http:\/\/(\d{1,3}(?:\.\d{1,3}){3})\/$/);
  if(!ready || !ready[2].split('.').every(n=>+n<256 && String(+n)===n) || +ready[2].split('.')[0]===0)return null;
  return {mode:ready[1]==='DC_READY'?'READY':ready[1].startsWith('首次')?'SAVED':'CHANGED',ip:ready[2]};
}
