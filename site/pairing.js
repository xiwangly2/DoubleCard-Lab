import qrcode from 'qrcode-generator';

export function wifiPayload(ssid,key){
  if(!/^DoubleCard-[A-F0-9]{4}$/.test(ssid) || !/^(?:[A-Z2-9]{12}|[A-Z2-9]{16})$/.test(key))
    throw Error('Invalid pairing data');
  return 'WIFI:T:WPA;S:'+ssid+';P:'+key+';;';
}

export function imageFor(text){
  const code=qrcode(0,'M');
  code.addData(text,'Byte');
  code.make();
  return code.createDataURL(6,24);
}

export function showPairing(parent,found,document){
  const pair=document.createElement('section');
  pair.className='pair';
  const add=(label,payload)=>{
    const item=document.createElement('div');
    const icon=document.createElement('img');
    const caption=document.createElement('span');
    icon.alt=label; icon.src=imageFor(payload);
    caption.textContent=label;
    item.append(icon,caption);
    if(found.mode==='RESCUE' && payload.startsWith('WIFI:')){
      const save=document.createElement('a');
      save.href=icon.src;
      save.download=found.ssid+'-recovery.gif';
      save.textContent='保存换网码（含密码）';
      item.append(save);
    }
    pair.append(item);
  };
  if(found.mode==='READY'){
    add('扫码打开管理页','http://'+found.ip+'/');
  }else{
    add('① 扫码连接 Wi-Fi',wifiPayload(found.ssid,found.key));
    add('② 扫码打开设置页','http://192.168.4.1/');
  }
  parent.append(pair);
}
