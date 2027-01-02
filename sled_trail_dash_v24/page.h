// The phone page. It lives in its own tab so the Arduino IDE doesn't trip over the JavaScript.
#pragma once
const char PAGE[] = R"HTML(<!doctype html><html lang=en><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>Trail Dash</title><style>
body{margin:0;background:#000;color:#fff;font:17px system-ui,sans-serif}
svg{display:block;width:100%}text{fill:#fff;text-anchor:middle;font-family:system-ui,sans-serif}
#main{display:flex;align-items:center}#main>*{width:50%;text-align:center}
#s{font-size:min(26vw,150px);font-weight:700;line-height:1;font-variant-numeric:tabular-nums}#u{font-size:22px;color:#bbb}
#b{padding:12px;font-size:19px;font-weight:600;text-align:center}
details{padding:14px}summary{padding:6px 0;color:#bbb}pre{font-size:14px;color:#bbb;white-space:pre-wrap}
input,button{font:inherit;padding:10px;border-radius:8px;border:1px solid #555;background:#222;color:#fff}input{width:9em}.k{font-size:14px;color:#bbb}.q{display:flex;align-items:center;gap:8px;margin:5px 0;font-size:15px}.q>span:first-child{width:6.6em}.q>span:last-child{width:5.6em;color:#bbb}
.t{flex:1;height:14px;background:#1a1a1a}.t i{display:block;height:14px;box-sizing:border-box;border:2px solid #fa0}.t .u{background:#0c0;border-color:#0c0}</style></head><body>
<svg id=c viewBox="0 0 480 84" role=img aria-label="Direction of travel"></svg>
<div id=main><div><div id=s>--</div><div id=u>km/h</div><div id=bt></div></div><svg id=g viewBox="-100 -100 200 200" role=img aria-label="Rider 2 and start point around you"></svg></div>
<div id=b>Connecting</div>
<details id=sd><summary>Satellites, live</summary><p id=sn role=status>Listening</p><div id=sl></div>
<p class=k>Solid green: in use. Outline: heard, but not locked. Above 30 is a good signal, below 20 is usually too weak.</p></details>
<details><summary>Settings and debug</summary>
<p><input id=nm maxlength=11 aria-label="Your name" placeholder="Your name"> <button onclick="post('/name',$('nm').value)">Save name</button></p>
<p><button onclick="post('/pair','')">Pair with Rider 2</button></p><p><label for=fw>Update over Wi-Fi: pick the file ending in _update.bin</label></p><p><input id=fw type=file accept=".bin,application/octet-stream" style="width:14em"> <button id=up onclick="update()">Update</button></p><p id=msg role=status></p><pre id=dbg></pre></details><script>
const $=i=>document.getElementById(i),dist=m=>m<1000?m+' m':(m/1000).toFixed(1)+' km',P=Math.PI/180;
const esc=t=>t.replace(/[&<>]/g,c=>'&#'+c.charCodeAt(0)+';');
let named=false,want=0,shown=0,known=false,last='';
async function post(u,b){try{const r=await fetch(u,{method:'POST',headers:{'Content-Type':'text/plain'},body:b});$('msg').textContent=await r.text()}catch(e){$('msg').textContent='That did not go through, try again'}}
function update(){
 const f=$('fw').files[0],say=t=>$('msg').textContent=t;
 if(!f)return say('Pick a file first');
 if(f.size>7340032)return say('This update is larger than the OTA application slot. Use the full cable image.');
 const d=new FormData(),x=new XMLHttpRequest();d.append('fw',f);$('up').disabled=true;say('Starting');
 x.upload.onprogress=e=>say('Updating '+Math.round(e.loaded/e.total*100)+'%. Stay close and keep this page open');
 x.onload=()=>{$('up').disabled=false;say(x.status==200?'Updated. The dash is restarting. Rejoin its Wi-Fi and reload this page':x.responseText)};
 x.onerror=()=>{$('up').disabled=false;say('The connection dropped. Reload and check the version below. If it has not changed, try again')};
 x.open('POST','/update');x.send(d)}
const SYS={G:'GPS',B:'BeiDou',R:'GLONASS',E:'Galileo'};
async function sats(){if($('sd').open)try{
 const l=await(await fetch('/sats',{cache:'no-store'})).json(),h=l.filter(s=>s[2]>0),q=l.length-h.length;
 $('sn').textContent=`Hears ${h.length}, using ${l.filter(s=>s[5]).length}`+(q?`. ${q} more should be up there, but no signal`:'');
 $('sl').innerHTML=h.map(s=>`<div class=q><span>${SYS[s[0]]||'Other'} ${s[1]}</span><span class=t><i class="${s[5]?'u':''}" style="width:${Math.min(s[2]*2,100)}%"></i></span><span>${s[2]} ${s[5]?'in use':'heard'}</span></div>`).join('')
}catch(e){$('sn').textContent='No answer from the dash'}
setTimeout(sats,1000)}
function compass(){
 const gap=((want-shown)%360+540)%360-180;shown+=gap*.12;
 const key=shown.toFixed(1)+known;if(key!==last){last=key;
 let h='';const col=known?'#fff':'#666';
 for(let d=0;d<360;d+=15){const o=((d-shown)%360+540)%360-180;if(Math.abs(o)>66)continue;
  const a=o*.3*P,x=r=>(240+r*Math.sin(a)).toFixed(1),y=r=>(820-r*Math.cos(a)).toFixed(1),n=d%45==0;
  h+=`<line x1=${x(800)} y1=${y(800)} x2=${x(n?784:791)} y2=${y(n?784:791)} stroke=${col} stroke-width=${n?3:1.5} />`;
  if(n)h+=`<text x=${x(770)} y=${y(762)} font-size=22 style="fill:${known&&d==0?'#f44':col}">${['N','NE','E','SE','S','SW','W','NW'][d/45]}</text>`}
 $('c').innerHTML=h+`<path d="M232 2H248L240 16Z" fill=${known?'#fa0':'#666'} />`}
 requestAnimationFrame(compass)}
function dot(m,deg,col,label){const r=Math.min(m/10,80),x=r*Math.sin(deg*P),y=-r*Math.cos(deg*P);
 return `<circle cx=${x} cy=${y} r=6 fill=${col} /><text x=${Math.max(-50,Math.min(50,x))} y=${y>70?y-11:y+18} font-size=12>${esc(label)}</text>`}
function gps(j){
 if(!j.fix)return $('g').innerHTML=`<text y=-2 font-size=20>Finding GPS</text><text y=20 font-size=13 style="fill:#bbb">${j.debug.Satellites} satellites</text>`;
 let h='<circle r=40 fill=none stroke=#444 /><circle r=80 fill=none stroke=#444 /><text y=-86 font-size=12>N</text>';
 if(j.startM>=0)h+=dot(j.startM,j.startDeg+j.hdg,'#0ff','Start '+dist(j.startM));
 if(j.buddyM>=0)h+=dot(j.buddyM,j.buddyDeg+j.hdg,'#0f0',j.buddy+' '+dist(j.buddyM));
 $('g').innerHTML=h+(j.hdgOk?`<path d="M0-13L8 9 0 4-8 9Z" fill=#fff transform=rotate(${j.hdg}) />`:'<circle r=6 fill=#fff />')}
async function tick(){try{
 const c=new AbortController(),k=setTimeout(()=>c.abort(),2000);
 const j=await(await fetch('/data',{signal:c.signal,cache:'no-store'})).json();clearTimeout(k);
 if(!named){$('nm').value=j.name;named=true}
 $('b').textContent=j.banner;$('b').style.background=j.bg;$('b').style.color=j.fg;
 $('bt').textContent=j.batt<0?'':'Battery '+j.batt+'%';$('bt').style.color=j.battLow?'#fa0':'#bbb';
 $('s').textContent=j.fix?j.kmh:'--';want=j.hdg;known=!!j.hdgOk;gps(j);
 $('dbg').textContent=Object.entries({'Top speed':j.top+' km/h','Trip':j.trip+' km','Altitude':j.fix?j.alt+' m':'--',...j.debug}).map(([k,v])=>k+': '+v).join('\n');
}catch(e){$('b').textContent='No connection to the dash';$('b').style.background='#a00';$('b').style.color='#fff'}
setTimeout(tick,300)}tick();compass();sats();</script></body></html>)HTML";
