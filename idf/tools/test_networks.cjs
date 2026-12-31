const vm=require('node:vm'), fs=require('node:fs'), path=require('node:path'), assert=require('node:assert/strict');
const code=fs.readFileSync(path.join(__dirname,'../components/net/networks.js'),'utf8');
function element(){return {dataset:{},children:[],setAttribute(k,v){this[k]=v},append(...x){this.children.push(...x)},replaceChildren(f){this.children=f.children}}}
async function main(){
  const nodes={}, by=id=>nodes[id]??=element();
  const label=element(), ssid={value:'',addEventListener(k,f){this[k]=f}};
  const pass={value:'not-a-real-key',closest:()=>label,focus(){}},auth={};
  const form={elements:{ssid,pass,auth},querySelector:by};
  const document={createElement:element,createDocumentFragment:element};
  let tick,scans=0;
  const context={document,clearInterval(){},setInterval:cb=>{tick=cb},fetch:async()=>({ok:true,json:async()=>{
    scans++;
    return ['wpa3','open','enterprise','mixed','wpa2'].map((mode,i)=>({mode,ssid:i===1?'guest':'ap',rssi:-30-i}));
  }})};
  vm.runInNewContext(code,context);
  context.bindNetworks('/scan',form);
  await new Promise(r=>setImmediate(r));
  const list=by('.wlList').children;
  assert.equal(scans,1);
  assert(list[2].disabled);
  list[1].onclick();
  assert.equal(auth.value,'open');assert.equal(pass.value,'');assert(label.hidden && !pass.required);
  list[0].onclick();
  assert.equal(auth.value,'wpa3');assert(!label.hidden && pass.required);
  list[3].onclick();assert.equal(auth.value,'mixed');
  list[4].onclick();assert.equal(auth.value,'wpa2');
  ssid.input();assert.equal(auth.value,'manual');
  tick();assert.equal(scans,1);
  await by('.wlRefresh').onclick();assert.equal(scans,2);
  const savedForm={elements:{ssid,pass,auth},querySelector:by};
  context.bindNetworks('/network/scan',savedForm,true);
  await new Promise(r=>setImmediate(r));
  assert(by('.wlList').children[1].disabled);
  context.bindNetworks('/network/scan',savedForm,true);
  await new Promise(r=>setImmediate(r));
  assert.equal(scans,4);
  console.log('PASS network selection, open, protected, manual, rescan and disabled auth');
}
main().catch(e=>{console.error(e);process.exitCode=1});
