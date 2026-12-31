import {build} from 'esbuild';
import {readFile,writeFile,copyFile,mkdir} from 'node:fs/promises';
import {createHash} from 'node:crypto';
import {segments, validateParts} from './protocol.js';
const dist='../dist/', root='public/';
const meta=JSON.parse(await readFile(dist+'manifest.json','utf8'));
if(!/^\d{8}\.\d{4}-dc2$/.test(meta.version)||meta.board!=='C3-AA'||meta.target!=='esp32c3')throw Error('Unexpected firmware family');
const checks=new Map((await readFile(dist+'SHA256SUMS','utf8')).trim().split(/\r?\n/).map(x=>x.split('  ').reverse()));
const digest=bytes=>createHash('sha256').update(bytes).digest('hex');
const prefix='firmware/'+meta.version+'/';
await mkdir(root+prefix,{recursive:true});
const parts=[];
for(const [name,address] of segments){
  const bytes=new Uint8Array(await readFile(dist+name));
  if(meta.serial['0x'+address.toString(16)]!==name||digest(bytes)!==checks.get(name))throw Error('Manifest mismatch: '+name);
  parts.push({name,address,data:bytes,sha256:digest(bytes)});
  await copyFile(dist+name,root+prefix+name);
}
validateParts(parts,meta.version);
const bundle={version:meta.version,files:parts.map(({name,address,sha256,data})=>({name,address,sha256,size:data.length}))};
const stamp=process.env.RELEASE_TAG||'v'+bundle.version;
if(!/^[A-Za-z0-9._-]+$/.test(stamp))throw Error('Invalid tag');
bundle.tag=stamp;
await writeFile(root+prefix+'manifest.json',JSON.stringify(bundle,null,2));
const result=await build({entryPoints:['main.js'],bundle:true,minify:true,platform:'browser',
  format:'esm',target:'es2022',write:false,define:{__FIRMWARE__:JSON.stringify(bundle)},legalComments:'inline'});
const code=result.outputFiles[0].contents;
const js='flasher-'+digest(code).slice(0,14)+'.js';
await writeFile(root+js,code);
const css=await readFile('style.css');
const sheet='style-'+digest(css).slice(0,14)+'.css';
await writeFile(root+sheet,css);
const page=(await readFile('index.html','utf8')).replace('main.js',js).replace('style.css',sheet)
  .replaceAll('@@VERSION@@',bundle.version).replaceAll('@@TAG@@',stamp);
await writeFile(root+'index.html',page);
await copyFile('board.svg',root+'board.svg');
await copyFile('mark.svg',root+'mark.svg');
const notices=['../LICENSE','qrcode.LICENSE','node_modules/@espressif/esptool-js/LICENSE','node_modules/esp-flasher-stub/LICENSE-APACHE',
  'node_modules/esp-flasher-stub/LICENSE-MIT','node_modules/pako/LICENSE','node_modules/atob-lite/LICENSE.md'];
const items=await Promise.all(notices.map(async f=>f+'\n\n'+await readFile(f,'utf8')));
await writeFile(root+'licenses.txt',items.join('\n\n-----------------------\n\n'));
console.log('Pages',bundle.version,stamp,code.length,'bytes, verified',bundle.files.length,'segments');
// The standalone edition contains no external resources, analytics or uploads.
const hash64=data=>createHash('sha256').update(data).digest('base64');
const dataUrl=async(mime,f)=>'data:'+mime+';base64,'+(await readFile(f)).toString('base64');
const script=Buffer.from(code).toString('utf8').replace(/\r\n?/g,'\n');
const style=css.toString('utf8').replace(/\r\n?/g,'\n');
if (/<\/script/i.test(script) || /<\/style/i.test(style)) throw Error('Unsafe inline delimiter');
const policy="default-src 'none'; connect-src 'none'; script-src 'sha256-"+hash64(script)+
  "'; style-src 'sha256-"+hash64(style)+"'; img-src data:; object-src 'none'; base-uri 'none'; form-action 'none'";
const embedded=Object.fromEntries(parts.map(p=>[p.name,Buffer.from(p.data).toString('base64')]));
const mark=await dataUrl('image/svg+xml','mark.svg');
const board=await dataUrl('image/svg+xml','board.svg');
const notice=await dataUrl('text/plain',root+'licenses.txt');
const standalone=page
  .replace(/(<meta http-equiv="Content-Security-Policy" content=")[^"]+/,(_,start)=>start+policy)
  .replace(/<link rel="stylesheet" [^>]*>/,()=>'<style>'+style+'</style>')
  .replace(/<script type="module" src="[^"]+"><\/script>/,'')
  .replaceAll('mark.svg',mark).replaceAll('board.svg',board)
  .replace('href="licenses.txt"','download="licenses.txt" href="'+notice+'"')
  .replace('href="./"','href="#"')
  .replaceAll('双卡网关在线刷机','双卡网关离线刷机')
  .replace('一根 USB 数据线，用浏览器完成备份、刷写和首次配网。','本页已内置固件。无需联网或安装 Python，使用 USB 数据线连接即可。')
  .replace(/<a class="download"[^>]*>.*?<\/a>/,'<div class="download">内置固件<span>'+bundle.version+'</span></div>')
  .replace('通过 HTTPS 打开本页','打开这个 HTML 文件')
  .replace(/<a href="https:\/\/github.com\/[^"]+\/DoubleCard-ota.bin">OTA 文件<\/a>/,'发布包中的 DoubleCard-ota.bin')
  .replace('</body>',()=>'<template id="localBundle">'+JSON.stringify(embedded)+'</template>\n<script type="module">'+script+'</script>\n</body>');
await mkdir('standalone',{recursive:true});
await writeFile('standalone/DoubleCard-offline.html',standalone);
console.log('Offline HTML',Buffer.byteLength(standalone),'bytes');
