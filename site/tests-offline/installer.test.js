import assert from 'node:assert/strict';
import test from 'node:test';
import fs from 'node:fs';
import vm from 'node:vm';
import {createHash} from 'node:crypto';
import {showPairing} from '../pairing.js';
import * as lib from '../protocol.js';

const html=fs.readFileSync('standalone/DoubleCard-offline.html','utf8');
const payload=html.match(/<template id="localBundle">([^<]+)<\/template>/)[1];
const packed=JSON.parse(payload);
const bytes=name=>new Uint8Array(fs.readFileSync('../dist/'+name));
const bundle=JSON.parse(fs.readFileSync('../dist/manifest.json'));
bundle.files=await Promise.all(lib.segments.map(async([name,address])=>({name,address,size:bytes(name).length,sha256:await lib.sha256(bytes(name))})));

test('standalone embeds verified release files and blocks network requests',async()=>{
  assert.match(html,/connect-src 'none'/);
  const markup=html.replace(/<script type="module">[\s\S]*?<\/script>/g,'');
  assert.doesNotMatch(markup,/<script[^>]+src=|<link rel="stylesheet"|<img[^>]*src="(?!data:)/);
  for(const kind of ['script','style']){
    const source=html.match(new RegExp('<'+kind+'[^>]*>([\\s\\S]*?)</'+kind+'>'))[1];
    const digest=createHash('sha256').update(source).digest('base64');
    assert(html.includes(kind+"-src 'sha256-"+digest+"'"));
  }
  for(const [name] of lib.segments)assert.deepEqual(new Uint8Array(Buffer.from(packed[name],'base64')),bytes(name));
  assert(html.includes(bundle.version));
});

test('offline mode uses local bytes through save, explicit consent, reset and setup',async()=>{
  const el=()=>({children:[],textContent:'',append(){},replaceChildren(){},classList:{toggle(){}},removeAttribute(){},setAttribute(){},querySelector(){return this;}});
  const elements={};
  const images=[];
  const node=id=>elements[id]??=el();
  node('localBundle').content={textContent:payload};
  node('steps').children=[el(),el(),el(),el()];
  let written=0,saved=null,reset=0,fetches=0;
  const fakePort={async close(){},async open(){this.readable={getReader(){return {async read(){return {value:new TextEncoder().encode('DC_SETUP DoubleCard-0000 ABCDEFGH2345 http://192.168.4.1/\r\n')}},releaseLock(){}}}}}};
  const fakeLoader=class{
    chip={CHIP_NAME:'ESP32-C3'};IS_STUB=true;
    async detectChip(){} async getSecurityInfo(){return {flashCryptCnt:0,parsedFlags:{}};}
    async runStub(){} async detectFlashSize(){return '4MB';}
    canVerifyWrittenFlashMd5(){return true;}
    async readFlash(off,n,cb){cb(null,n);return new Uint8Array(n)}
    async writeFlash(o){assert(saved);assert.equal(o.eraseAll,false);assert.equal(o.fileArray.length,4);written++}
    async after(){reset++}
  };
  const mocked={...lib,showPairing, __FIRMWARE__:bundle,ESPLoader:fakeLoader,Transport:class{async disconnect(){}},
    location:{protocol:'file:'},document:{getElementById:node,createElement:tag=>{const e=el();if(tag==="img")images.push(e);return e;}},
    window:{isSecureContext:true,addEventListener(){},async showSaveFilePicker(){return {async createWritable(){return {async write(v){saved=v;},async close(){}}},async getFile(){return{async arrayBuffer(){return saved;}}}}}},
    navigator:{serial:{requestPort:async()=>fakePort}},crypto,isSecureContext:true,
    fetch:async()=>{fetches++;throw new Error('No Internet');},TextDecoder,TextEncoder,atob,setTimeout,clearTimeout,Uint8Array};
  vm.runInNewContext(fs.readFileSync('main.js','utf8').replace(/^import.*$/gm,''),mocked);
  const click=async id=>{assert.equal(node(id).disabled,false);await node(id).onclick()};
  await click('primary');assert.equal(node('title').textContent,'备份原有固件');
  await click('primary');await click('primary');
  assert.equal(saved.byteLength,4194304);assert.equal(written,0);assert.equal(node('primary').disabled,true);
  node('confirm').checked=true;node('confirm').onchange();await click('primary');
  await new Promise(r=>setImmediate(r));
  assert.equal(written,1);assert.equal(reset,1);assert.equal(fetches,0);
  assert.equal(node('title').textContent,'连接配网热点');
  assert.equal(images.length,2);assert(images.every(x=>x.src.startsWith('data:image/gif;base64,')));
});
