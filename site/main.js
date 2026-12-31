import {showPairing} from './pairing.js';
import {ESPLoader,Transport} from '@espressif/esptool-js';
import {backup,getFirmware,hasLabLayout,identify,install,readBootLine,sha256,UserError} from './protocol.js';

if (location.protocol==='http:' && !window.isSecureContext) {
  const secure=new URL(location.href);
  secure.protocol='https:';
  location.replace(secure);
}
const bundle=__FIRMWARE__;
const embedded=document.getElementById('localBundle');
const offline=location.protocol==='file:' || !!embedded;
const $=id=>document.getElementById(id);
const primary=$('primary'),secondary=$('secondary');
let port,transport,loader,files,dump,receipt,reader,watchTimer;
let locked=false,writing=false,written=false;
const supported=window.isSecureContext && !!navigator.serial && !!crypto.subtle;
const filter=[{usbVendorId:0x303a,usbProductId:0x1001}];
const terminal={clean(){},write(){},writeLine(){}};
function note(msg=''){ $('warn').hidden=!msg; $('warn').textContent=msg; }
function progress(name,n,total){
  const pct=Math.min(100,Math.floor(n*100/total));
  $('progress').hidden=false;
  $('progress').querySelector('progress').value=pct;
  $('label').textContent=name; $('percent').textContent=pct+'%';
}
function bind(el,label,action){
  el.hidden=!label;el.disabled=!label;
  el.querySelector('span').textContent=label||'';
  el.onclick=action?()=>run(action):null;
}
function view(step,title,help,one,action,two,other){
  [...$('steps').children].forEach((el,i)=>{
    el.classList.toggle('done',i+1<step);
    if(i+1===step)el.setAttribute('aria-current','step');else el.removeAttribute('aria-current');
  });
  $('title').textContent=title;$('help').textContent=help;
  note();$('checks').hidden=true;$('progress').hidden=true;
  $('credentials').hidden=true;$('credentials').replaceChildren();
  $('compat').textContent='';
  bind(primary,one,action);bind(secondary,two,other);
}
function info(key,value){
  const row=document.createElement('div'),label=document.createElement('span'),field=document.createElement('b');
  label.textContent=key;field.textContent=value;row.append(label,field);
  $('credentials').hidden=false;$('credentials').append(row);
}
function home(){
  written=false;
  view(1,'连接开发板','用数据线将开发板接入电脑，关闭串口监视器。在弹出的窗口里选择 USB JTAG/Serial 设备。','选择 USB 设备',connect,'只读取配网信息',readOnly);
  $('compat').textContent='请使用电脑上的 Chrome 或 Edge 浏览器。';
  if(!supported){
    primary.disabled=secondary.disabled=true;
    note(offline?'请将 HTML 文件保存到本机，用桌面版 Chrome 或 Edge 打开。不要使用内置预览器。':!isSecureContext?'请使用 HTTPS 打开本页。':'当前浏览器没有 Web Serial，请用桌面版 Chrome 或 Edge 打开。');
  }
}
async function close(reset=false){
  clearTimeout(watchTimer);
  const r=reader;reader=null;
  if(r)try{await r.cancel();}catch{}
  if(reset && loader?.chip){try{await loader.after('hard_reset');}catch{}}
  if(transport){try{await transport.disconnect();}catch{}}
  if(port?.readable && !port.readable.locked){try{await port.close();}catch{}}
  port=transport=loader=files=dump=receipt=null;
}
async function run(fn){
  if(locked || !supported)return;
  locked=true;
  try{await fn();}
  catch(e){
    const interrupted=writing;
    writing=false;
    await close(!interrupted);
    if(written){
      view(4,'写入已验证','串口已经离线。请重新连接，选择只读取配网信息并点按 RESET（EN）。','重新读取',readOnly,'返回首页',home);
    }else{
      home();
      if(e?.name!=='NotFoundError' && e?.name!=='AbortError'){
        note(e instanceof UserError?e.message:interrupted?'写入或校验中断。保留备份，重新进入下载模式后重试。':'未能完成连接或读取。请关闭占用串口的软件，检查 USB 数据线和网络后重试。');
      }
    }
  }finally{locked=false;}
}
async function leave(){await close(true);home();}
async function connect(){
  port=await navigator.serial.requestPort({filters:filter});
  view(1,'正在核对固件',offline?'正在校验本地四段固件，请勿断开设备。':'正在从本站下载四段固件并校验 SHA-256，请勿断开设备。');
  const packed=embedded?JSON.parse(embedded.content.textContent):null;
  files=await getFirmware(bundle,async path=>{
    if(offline){
      if(!packed)throw new UserError('离线包不完整，请从 Releases 重新下载 DoubleCard-offline.html。');
      const encoded=packed[path.split('/').pop()];
      if(typeof encoded!=='string')throw new UserError('内置固件不完整，请重新下载。');
      const str=atob(encoded), bytes=new Uint8Array(str.length);
      for(let i=0;i<str.length;i++)bytes[i]=str.charCodeAt(i);
      return bytes;
    }
    const res=await fetch(path,{cache:'no-cache',credentials:'omit',redirect:'error'});
    if(!res.ok)throw new UserError('固件下载失败。请刷新页面，检查最新版本。');
    return new Uint8Array(await res.arrayBuffer());
  });
  view(1,'识别芯片','正在进入下载模式，检查芯片型号、Flash 容量和安全状态。');
  transport=new Transport(port);
  loader=new ESPLoader({transport,baudrate:115200,romBaudrate:115200,terminal,debugLogging:false});
  await identify(loader);
  view(2,'备份原有固件','已识别 ESP32-C3 · 4 MiB。备份包含网络配置和私人短信。请将它保存到本机，完成后再决定是否刷写。','读取完整备份',readBackup,'退出并重启设备',leave);
  $('compat').textContent='USB 只能识别芯片，请自行核对 C3-AA 双模组板型。';
}
async function readBackup(){
  view(2,'读取并校验备份','整个过程可能需要几分钟。请保持此页面打开，避免电脑休眠。');
  dump=await backup(loader,(n,total)=>progress('正在读取 4 MiB Flash',n,total));
  receipt=await sha256(dump);
  view(2,'备份已就绪','请保存到安全位置，勿将备份提交到 GitHub。','保存备份',save,'退出并重启设备',leave);
  info('SHA-256',receipt);
}
async function save(){
  const name='DoubleCard-backup-'+receipt.slice(0,12)+'.bin';
  if('showSaveFilePicker' in window){
    let handle;
    try{ handle=await window.showSaveFilePicker({suggestedName:name,types:[{description:'Flash 备份',accept:{'application/octet-stream':['.bin']}}]}); }
    catch(e){if(e.name==='AbortError')return;throw e;}
    try {
      const stream=await handle.createWritable();
      try {await stream.write(dump);await stream.close();}catch(e){await stream.abort().catch(()=>{});throw e;}
      const saved=await handle.getFile();
      if(await sha256(await saved.arrayBuffer())!==receipt)throw new Error();
    }catch{note('未能验证保存的文件，请换一个可写目录重新保存。');return;}
  }else{
    const link=document.createElement('a');
    link.href=URL.createObjectURL(new Blob([dump],{type:'application/octet-stream'}));
    link.download=name;link.click();setTimeout(()=>URL.revokeObjectURL(link.href),60000);
  }
  const same=hasLabLayout(dump,files);
  view(3,'确认刷写','即将写入 '+bundle.version+'。写入期间请保持供电，切勿关闭或刷新此页面。','开始刷写',flash,'退出并重启设备',leave);
  note(same?'已识别相同分区表。将重置 OTA 启动选择，保留配置和收件箱。日常升级也可退出后在设备后台上传 OTA 包。':'检测到不同或全新分区表。将覆盖旧系统，原有短信和配置可能无法使用。');
  $('checks').hidden=false;$('confirm').checked=false;primary.disabled=true;
  $('confirm').onchange=()=>{primary.disabled=!$('confirm').checked;};
  $('compat').textContent=name+' · 4 MiB';
}
async function flash(){
  if(!receipt||!dump||!$('confirm').checked)return;
  view(3,'正在刷写','按地址分段写入，每段都会校验。请勿操作开发板按键。');
  writing=true;
  await install(loader,files,bundle.version,true,(n,t,i)=>progress(['引导程序','分区表','启动信息','双卡网关应用'][i],n,t));
  writing=false;written=true;
  dump=receipt=files=null;
  await loader.after('hard_reset');
  await transport.disconnect();loader=transport=null;
  await bootRead();
}
async function readOnly(){
  written=false;
  port=await navigator.serial.requestPort({filters:filter});
  await bootRead();
}
async function bootRead(){
  view(4,written?'刷写校验通过':'读取配网信息','正在监听 USB。新设备请等待启动或点按 RESET（EN）。已配置设备正常启动后，按住 BOOT 约 5 秒再松手获取换网码，或持续按到 10 秒开启增强开放热点。','','','停止读取',leave);
  await port.open({baudRate:115200,bufferSize:65536});
  reader=port.readable.getReader();
  listenFor(reader,120000);
  void monitor(reader);
}
function listenFor(current,ms){
  clearTimeout(watchTimer);
  watchTimer=setTimeout(()=>{if(reader===current)current.cancel().catch(()=>{});},ms);
}
function showHotspot(found){
  if(found.mode==='HELP'){
    view(4,'应急换网 · 3 分钟','手机在 Wi-Fi 列表中选择下方增强开放热点（OWE），保持连接，打开设置地址并用原管理员账号登录。只在可信环境使用。','停止读取并清除',leave);
    info('热点',found.ssid);info('设置地址','http://192.168.4.1/');
    $('compat').textContent='不支持 OWE 时，请按住 BOOT 约 5 秒再松开，使用带密码的换网码。';
    return;
  }
  const setup=found.mode==='SETUP';
  view(4,setup?'连接配网热点':'连接换网热点',
    '先忘记手机中同名的旧热点，扫第一个码并保持连接。若未弹出设置页，扫第二个码。'+
    (setup?'请单独记下设置成功页的换网密码。':'用原管理账号和密码登录。'),
    '停止读取并清除',leave);
  try{showPairing($('credentials'),found,document);}catch{note('二维码生成失败，请按下方名称和密码手动连接。');}
  info('热点',found.ssid);info('密码',found.key);info('设置地址','http://192.168.4.1/');
  $('compat').textContent='请保持 USB 连接，页面将自动更新。请勿分享二维码和密码。';
}
function showAddress(ip,title,help,watching=false){
  view(4,title,help,watching?'停止读取并清除':'完成并清除信息',watching?leave:home,
    watching?null:'再次读取',watching?null:readOnly);
  try{showPairing($('credentials'),{mode:'READY',ip},document);}catch{note('请手动打开下方地址。');}
  info('管理地址','http://'+ip+'/');
  $('compat').textContent=watching?'正在监听 USB，请保持连接。':'已停止读取，可独立供电。';
}
async function monitor(current){
  const decoder=new TextDecoder();
  let pending='',mode='',result,provisional;
  try{
    reading: while(reader===current){
      const {done,value}=await current.read();
      if(done || reader!==current)break;
      const lines=(pending+decoder.decode(value,{stream:true})).split('\n');
      pending=lines.pop().slice(-180);
      for(const line of lines){
        const found=readBootLine(line);
        if(!found)continue;
        if(['SETUP','RESCUE','HELP'].includes(found.mode)){
          mode=found.mode;provisional=null;
          showHotspot(found);
          listenFor(current,(mode==='HELP'?3:15)*60*1000);
        }else if(found.mode==='RESTART' && mode && mode!=='SAVED'){
          mode='';provisional=null;
          view(4,'设备重新启动','正在等候新的配网信息，旧二维码已清除。','停止读取',leave);
          listenFor(current,120000);
        }else if(found.mode==='SAVED' && mode==='SETUP'){
          mode='SAVED';provisional=found.ip;
          showAddress(provisional,'设置已保存','约 30 秒后自动重启。请记下手机上的换网密码，等待确认管理地址。',true);
          listenFor(current,120000);
        }else if(mode==='RESCUE' || mode==='HELP'){
          // AP+STA startup and rollback can emit DC_READY for the previous router.
          if(found.mode==='CLOSED')break reading;
          if(found.mode==='CHANGED'){result=found;break reading;}
        }else if(found.mode==='READY'){
          if(!mode && !written){
            // Leave time for BOOT even if DHCP completed just before the button press.
            provisional=found.ip;
            showAddress(provisional,'设备已联网','如需换网，现在按住 BOOT 约 5 秒。',true);
          }else{result=found;break reading;}
        }
      }
    }
  }catch{}finally{current.releaseLock();}
  if(reader!==current)return;
  reader=null;
  $('credentials').replaceChildren();
  await close();
  if(result){
    showAddress(result.ip,result.mode==='CHANGED'?'换网成功':'设备已联网','手机或电脑连到相同网络，在浏览器打开下方管理地址。');
  }else if(provisional){
    showAddress(provisional,mode==='SAVED'?'设置已保存，等待确认联网':'设备已联网',
      mode==='SAVED'?'下方是保存时的地址。USB 未确认重启后的地址，请在同一网络验证。':'手机或电脑连到相同网络后打开下方地址。');
  }else{
    view(4,written?'写入已验证':'已停止读取','热点已关闭、串口断开或等待超时。新设备重新读取时点按 RESET，换网时请长按 BOOT 5 秒。无需重新刷写。','重新读取',readOnly,'返回首页',home);
  }
}
window.addEventListener('beforeunload',event=>{
  if(writing||loader){event.preventDefault();event.returnValue='';}
});
window.addEventListener('pagehide',()=>{
  if(!writing)void close(true);
  $('credentials').replaceChildren();
});
home();
