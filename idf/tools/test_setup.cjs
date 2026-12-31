// Exercise the actual first-run script with a mocked AP, no browser or radio needed.
const fs=require('node:fs'), path=require('node:path'), vm=require('node:vm'), assert=require('node:assert/strict');
const html=fs.readFileSync(path.join(__dirname,'../components/net/setup.html'),'utf8');
const script=new vm.Script(html.match(/<script>([\s\S]+)<\/script>/)[1]);
async function simulate(bot,success,wrong=false){
  const fields={};
  const checked=[{dataset:{bit:'1'}},{dataset:{bit:'8'}}];
  const get=id=>fields[id] ||= {checked:false,hidden:false,querySelectorAll:()=>checked,append(){},reset(){}};
  const requests=[];
  const form={admin:'Test-Form-001',confirm:wrong?'different':'Test-Form-001'};
  if(bot)Object.assign(form,{hook:' https://example.invalid ',style:'text'});
  script.runInNewContext({document:{getElementById:get,createElement:()=>({})},URLSearchParams,
    FormData:function(){ return form; },
    fetch:async (url,options)=>{
      if(url==='/result')return {json:async()=>({saved:false})};
      if(url==='/scan')return {json:async()=>['test-network']};
      assert.equal(url,'/save');
      requests.push(options);
      return {json:async()=>success?{saved:true,ip:'192.0.2.37',host:'lab'}:{error:'网络连接失败'}};
    }});
  get('useBot').checked=bot;
  get('useBot').onchange();
  await get('setup').onsubmit({preventDefault(){}});
  if(wrong){assert.equal(requests.length,0);return;}
  assert.equal(requests[0].headers['X-DoubleCard-Setup'],'1');
  assert.equal(requests[0].body.get('mask'),bot?'9':null);
  assert.equal(get('setup').hidden,success);
  if(success)assert.equal(get('dest').textContent,'http://192.0.2.37/');
  else assert.equal(get('msg').textContent,'网络连接失败');
}
(async()=>{
  await simulate(false,true);
  await simulate(true,true);
  await simulate(true,false);
  await simulate(false,true,true);
  console.log('PASS setup client, optional bot, per-SIM rules, wrong password, retry and IP display');
})().catch(e=>{console.error(e);process.exitCode=1;});
