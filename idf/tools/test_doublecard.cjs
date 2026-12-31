// Offline test. All network and DOM functions below are in-memory doubles.
const fs = require("node:fs");
const path = require("node:path");
const assert = require("node:assert/strict");
const vm = require("node:vm");
const html = fs.readFileSync(path.join(__dirname, "../components/web/web/index.html"), "utf8");
for (const m of html.matchAll(/<script>([\s\S]*?)<\/script>/g)) new vm.Script(m[1]);
const start = html.indexOf("  function sendSms(){");
const end = html.indexOf("\n  }", start);
assert(start >= 0 && end > start);
const invoke = new vm.Script(html.slice(start, end+4)+"\nsendSms();");
for (const [sim, ready, accept, sends] of [[1,true,true,1],[2,true,true,1],[2,false,true,0],[1,true,false,0]]) {
  const el = {mPhone: {value:"00000000000"}, mText: {value:"合成 + & = 测试"}};
  const requests = [];
  let confirms = 0;
  invoke.runInNewContext({
    $: id => el[id] || (el[id]={}),
    dualSim: ()=>true, simMeta: i=>({ready:i===sim && ready}),
    selSim: ()=>sim, simName: n=>"card"+n, t:s=>s,
    toast:()=>{}, busy:()=>{},
    confirm: text=>{ confirms++; assert(text.includes("SIM "+sim+" · card"+sim));return accept; },
    api: (url,options)=>{requests.push({url,options});return new Promise(()=>{});}
  });
  assert.equal(confirms, ready ? 1 : 0);
  assert.equal(requests.length,sends);
  if (sends) {
    assert.equal(requests[0].url,"/sendsms?json=1&sim="+sim);
    assert.equal(requests[0].options.method,"POST");
    assert.equal(new URLSearchParams(requests[0].options.body).get("content"),el.mText.value);
  }
}
console.log("Two slots, cancel, offline and message encoding passed. No modem access.");
