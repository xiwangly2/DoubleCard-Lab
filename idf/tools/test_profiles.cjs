const vm=require('node:vm'),fs=require('node:fs'),path=require('node:path'),assert=require('node:assert/strict');
const html=fs.readFileSync(path.join(__dirname,'../components/web/web/network.html'),'utf8');
const script=new vm.Script(html.match(/<script>([\s\S]*?)<\/script>/)[1]);
async function simulate(ap){
  const field=()=>({children:[],append(...v){this.children.push(...v)},replaceChildren(){this.children=[]},
    scrollIntoView(){},querySelector(){return {closest:()=>({})}},reset(){this.didReset=true}});
  const fields={},get=k=>fields[k]??=field();
  const calls=[];
  const observed=[{ssid:'Home',current:true,auth:'personal'},{ssid:'<b>Phone</b>',current:false,auth:'wpa3'}];
  const flush=()=>new Promise(resolve=>setImmediate(resolve));
  const fake={document:{createElement:field,getElementById:get},confirm:()=>true,URLSearchParams,
    FormData:function(){return {ssid:'New',pass:'sample-only',auth:'wpa3'};},
    fetch:async (url,opts)=>{
      calls.push([url,opts]);
      if(opts.method==='POST') assert.equal(opts.headers['X-DoubleCard-Request'],'1');
      return {ok:true,json:async()=>({success:true,on_ap:ap,changed:url.endsWith('replace'),
          ip:'192.0.2.9',networks:observed})};
    }};
  script.runInNewContext(fake);
  await flush();
  if(ap){
    assert.equal(calls.length,1);
    await get('change').onsubmit({target:get('change'),preventDefault(){}});
    assert.equal(calls[1][0],'/network/replace');
    assert.equal(get('addr').textContent,'http://192.0.2.9/');
    return;
  }
  assert.equal(calls[1][0],'/network/profiles');
  const rows=get('rows').children;
  assert.equal(rows.length,2);
  assert.equal(rows[1].children[0].textContent,'2 · <b>Phone</b>');
  assert.equal(rows[0].children.length,3);
  for(const [action,index] of [['prefer',3],['trial',4],['remove',5]]){
    get('rows').children[1].children[index].onclick();await flush();
    const [url,opts]=calls.at(-1);
    assert.equal(url,'/network/profiles');
    assert.equal(opts.body.get('action'),action);
    assert.equal(opts.body.get('ssid'),observed[1].ssid);
    assert.equal(opts.body.has('pass'),false);
  }
  get('add').onclick();
  await get('change').onsubmit({target:get('change'),preventDefault(){}});
  assert.equal(calls.at(-1)[1].body.get('action'),'save');
  assert.equal(calls.at(-1)[1].body.get('auth'),'wpa3');
  assert(get('change').hidden && get('change').didReset);
}
(async()=>{await simulate(false);await simulate(true);console.log('PASS LAN-only profiles UI, safe name, priority, trial, removal and AP isolation')})().catch(e=>{console.error(e);process.exitCode=1});
