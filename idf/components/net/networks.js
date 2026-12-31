/* Runs locally on the configuration AP. SSIDs are always rendered as text. */
function bindNetworks(path,form,protectedOnly=false){
  if(form._restartScan){form._restartScan();return}
  const list=form.querySelector('.wlList'),refresh=form.querySelector('.wlRefresh');
  const state=form.querySelector('.wlInfo'),ssid=form.elements.ssid;
  const pass=form.elements.pass, auth=form.elements.auth,open=form.querySelector('.wlOpen');
  const names={open:'开放网络',wpa2:'WPA2',wpa3:'WPA3',mixed:'WPA2 / WPA3',owe:'OWE',enterprise:'企业认证',unsupported:'其他加密'};
  let loading=false;
  function setMode(mode){
    auth.value=mode;
    open.checked=mode==='open';
    pass.required=!open.checked;
    pass.closest('label').hidden=open.checked;
    if(open.checked)pass.value='';
    state.textContent=open.checked?'开放网络没有密码。请确认这是可信网络。':
      mode==='manual'?'手动输入网络名称和密码，开放网络请单独勾选。':names[mode]+' · 请输入此网络的密码';
  }
  function choose(ap){
    if(ssid.value!==ap.ssid)pass.value='';
    ssid.value=ap.ssid;setMode(ap.mode);
    for(const b of list.children)b.setAttribute('aria-pressed',String(b.dataset.name===ap.ssid && b.dataset.mode===ap.mode));
    if(!open.checked)pass.focus();
  }
  ssid.addEventListener('input',()=>{setMode('manual');pass.value='';});
  open.onchange=()=>setMode(open.checked?'open':'manual');
  setMode('manual');
  async function scan(){
    if(loading||form.hidden||document.hidden||form.querySelector('button[type=submit]').disabled)return;
    loading=true;refresh.disabled=true;refresh.textContent='扫描中…';
    try{
      const response=await fetch(path,{cache:'no-store'});
      if(!response.ok)throw Error();
      const rows=await response.json();
      if(!Array.isArray(rows)){state.textContent='正在连接或扫描，请稍后刷新。';return}
      const fragment=document.createDocumentFragment();
      rows.sort((a,b)=>b.rssi-a.rssi).forEach(ap=>{
        const b=document.createElement('button');
        b.type='button';b.dataset.name=ap.ssid;b.dataset.mode=ap.mode;
        const label=document.createElement('span'),detail=document.createElement('small');
        label.textContent=ap.ssid;
        b.disabled=(protectedOnly && ap.mode==='open')||!['open','wpa2','mixed','wpa3'].includes(ap.mode);
        detail.textContent=(names[ap.mode]||'未知')+' · '+ap.rssi+' dBm'+(b.disabled?' · 不支持':'');
        b.setAttribute('aria-pressed',String(ap.ssid===ssid.value&&ap.mode===auth.value));
        b.append(label,detail);b.onclick=()=>choose(ap);fragment.append(b);
      });
      list.replaceChildren(fragment);
      if(!ssid.value)state.textContent=rows.length?'点击网络即可选择，列表可滚动。':'未发现网络，可手动输入或重新扫描。';
    }catch(e){state.textContent='扫描暂不可用，可手动输入或刷新。'}
    finally{loading=false;refresh.disabled=false;refresh.textContent='重新扫描'}
  }
  refresh.onclick=scan;
  let timer;
  form._restartScan=()=>{
    clearInterval(timer);setMode('manual');scan();
    timer=setInterval(()=>{if(form.hidden){clearInterval(timer);return}if(!ssid.value)scan()},15000);
  };
  form._restartScan();
}
