#pragma once

const char CONTROL_HTML[] PROGMEM = R"rawliteral(
<!doctype html><html lang="th"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,user-scalable=no">
<title>Robot Control</title>
<style>
body{font-family:system-ui,sans-serif;background:#111;color:#eee;margin:0;padding:16px}
h1{font-size:20px;margin:0 0 10px}
h2{font-size:16px;margin:0 0 8px}
.card{background:#1c1c1c;border-radius:12px;padding:14px;margin-bottom:14px;max-width:420px}
.ang{font-size:34px;font-weight:700}
.sub{color:#999;font-size:13px}
input[type=number]{width:80px;font-size:17px;padding:8px;border-radius:8px;border:1px solid #444;background:#000;color:#fff}
input[type=text]{width:100%;box-sizing:border-box;font-size:16px;padding:10px;border-radius:8px;border:1px solid #444;background:#000;color:#fff;margin-top:8px}
button{font-size:15px;padding:10px 12px;margin:3px 2px;border:0;border-radius:8px;cursor:pointer;color:#fff;background:#333}
button.go{background:#6c4bd1}
button.pm{background:#2a6fdb}
.pre{display:grid;grid-template-columns:repeat(5,1fr);gap:4px;margin-top:6px}
.pre button{margin:0;padding:9px 0;font-size:14px}
.pre button.zero{background:#2fa04f}
.pad{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;touch-action:none;user-select:none;-webkit-user-select:none}
.pad button{margin:0;padding:18px 0;font-size:20px;background:#2a6fdb;touch-action:none}
.pad button.x{background:#c0392b}
.row{display:grid;grid-template-columns:repeat(2,1fr);gap:8px;margin-top:8px;touch-action:none;user-select:none;-webkit-user-select:none}
.row button{margin:0;background:#6c4bd1;touch-action:none}
.row button.alt{background:#2a8a8a}
input[type=range]{width:100%}
.sr{display:flex;justify-content:space-between;padding:7px 0;border-bottom:1px solid #2a2a2a;font-size:14px}
.sr:last-child{border-bottom:0}
.sr b{font-variant-numeric:tabular-nums;text-align:right}
.bar{height:6px;background:#2a2a2a;border-radius:3px;margin-top:4px;overflow:hidden}
.bar>i{display:block;height:100%;width:0;background:#2a6fdb}
a{color:#7ab}
</style></head><body>
<h1>ควบคุมหุ่นยนต์</h1>

<div class="card">
  <h2>เซนเซอร์</h2>
  <div class="sr"><span>HC-SR04 ระยะ</span><b id="s_dist">—</b></div>
  <div class="sr"><span>KY-001 อุณหภูมิ</span><b id="s_temp">—</b></div>
  <div class="sr"><span>LDR แสง</span><b id="s_ldr">—</b></div>
  <div class="bar"><i id="b_ldr"></i></div>
  <div class="sr"><span>HW-485 A0</span><b id="s_a0">—</b></div>
  <div class="bar"><i id="b_a0"></i></div>
  <div class="sr"><span>HW-485 D0</span><b id="s_d0">—</b></div>
  <div class="sr"><span>MPU เอียง (pitch / roll)</span><b id="s_tilt">—</b></div>
  <div class="sr"><span>MPU accel (g)</span><b id="s_acc">—</b></div>
  <div class="sr"><span>MPU gyro (°/s)</span><b id="s_gyr">—</b></div>
  <div class="sr"><span>MPU อุณหภูมิชิป</span><b id="s_mt">—</b></div>
</div>

<div class="card">
  <h2>สั่งด้วยเสียง</h2>
  <div class="sub">เดินกลาง · ถอยกลาง · สไลด์ซ้าย/ขวา/หน้าซ้าย/หน้าขวา/หลังซ้าย/หลังขวา · หยุด<br>ฐานซ้าย/ฐานขวา · ขึ้น/ลง · เปิด/ปิด</div>
  <select id="vlang" style="font-size:15px;padding:9px;border-radius:8px;border:1px solid #444;background:#000;color:#fff">
    <option value="th-TH">ภาษาไทย (th-TH)</option>
    <option value="en-US">English (en-US)</option>
  </select>
  <button id="mic" style="background:#c0392b" onclick="toggleMic()">เริ่มฟัง</button>
  <div class="sub" id="vheard" style="margin-top:6px">—</div>
  <input type="text" id="vt" placeholder="พิมพ์ หรือกดไมค์บนคีย์บอร์ดมือถือ">
  <button class="go" onclick="vSend($('vt').value)">ส่งคำสั่ง</button>
</div>

<div class="card">
  <h2>รถ Mecanum</h2>
  <div class="sub">กดค้างเพื่อวิ่ง ปล่อยแล้วหยุด</div>
  <div class="sub" style="margin:8px 0 2px">ความเร็ว: <b id="spv">180</b>/255</div>
  <input type="range" id="sp" min="0" max="255" value="180" oninput="setSpeed(this.value)">
  <div class="pad" id="pad" style="margin-top:10px"></div>
  <div class="row" id="row"></div>
</div>

<div class="card">
  <h2>Servo ทุกตัว</h2>
  <button style="background:#2fa04f" onclick="allZero()">ทุกตัวไปที่ 0°</button>
</div>

<div id="cards"></div>
<p class="sub">Servo แบบตำแหน่ง แต่ละตัวมีช่วงมุมของตัวเอง<br>
<a href="/wifi">เปลี่ยน WiFi</a></p>

<script>
// ---------- เซนเซอร์ ----------
const $=id=>document.getElementById(id);
const f=(v,d,u)=>(v==null?'—':v.toFixed(d)+(u||''));
async function pollS(){
  try{
    const s=await (await fetch('/api/sensors')).json();
    $('s_dist').textContent=f(s.dist,1,' cm');
    $('s_temp').textContent=f(s.temp,1,' °C');
    $('s_ldr').textContent=s.ldr.raw==null?'—':s.ldr.raw+' ('+s.ldr.pct+'%)';
    $('b_ldr').style.width=(s.ldr.pct??0)+'%';
    $('s_a0').textContent='—';
    $('b_a0').style.width='0%';
    const digitalLevel=s.hw.d0?'HIGH':'LOW';
    $('s_d0').textContent=s.hw.d0==null?'—':digitalLevel;
    const m=s.mpu;
    if(m.ok){
      $('s_tilt').textContent=f(m.pitch,1,'°')+' / '+f(m.roll,1,'°');
      $('s_acc').textContent=f(m.ax,2)+', '+f(m.ay,2)+', '+f(m.az,2);
      $('s_gyr').textContent=f(m.gx,1)+', '+f(m.gy,1)+', '+f(m.gz,1);
      $('s_mt').textContent=f(m.temp,1,' °C');
    }else{
      ['s_tilt','s_acc','s_gyr','s_mt'].forEach(k=>$(k).textContent='ไม่พบ MPU-6050');
    }
  }catch(e){}
}
setInterval(pollS,500);pollS();

// ---------- เสียง ----------
const SR=window.SpeechRecognition||window.webkitSpeechRecognition;
let rec=null,wantListen=false;
async function syncServos(){
  try{
    const s=await (await fetch('/api/state')).json();
    if(CFG.length)s.servos.forEach((c,i)=>show(i,c.angle));
  }catch(e){}
}
async function vSend(t){
  t=(t||'').trim(); if(!t)return;
  $('vheard').textContent='ได้ยิน: '+t;
  try{
    const r=await (await fetch('/api/voice?text='+encodeURIComponent(t))).json();
    $('vheard').textContent='ได้ยิน: '+t+' → '+(r.ok?r.did:'ไม่พบคำสั่ง');
    syncServos();
  }catch(e){$('vheard').textContent='ส่งคำสั่งไม่สำเร็จ';}
}
function toggleMic(){
  if(!SR){alert('เบราว์เซอร์นี้ไม่รองรับ ให้พิมพ์หรือใช้ไมค์บนคีย์บอร์ดแทน');return;}
  if(wantListen){
    wantListen=false;
    if(rec){rec.stop();}
    return;
  }
  wantListen=true;
  $('mic').textContent='หยุดฟัง';
  startListen();
}
// ฟังทีละประโยค (continuous=false) แล้วเริ่มใหม่เอง: เสถียรกว่าบน Android Chrome
function startListen(){
  rec=new SR();
  rec.lang=$('vlang').value;
  rec.continuous=false;
  rec.interimResults=true;
  rec.maxAlternatives=3;
  let last='',handled=false;
  rec.onstart=()=>{$('vheard').textContent='กำลังฟัง… พูดได้เลย';};
  rec.onresult=e=>{
    let interim='',fin='';
    for(let i=e.resultIndex;i<e.results.length;i++){
      const r=e.results[i];
      if(r.isFinal)fin+=r[0].transcript; else interim+=r[0].transcript;
    }
    const shown=fin||interim;
    if(shown){last=shown.trim();$('vheard').textContent='ได้ยิน: '+last;}
    if(fin&&!handled){handled=true;vSend(fin.trim());}
  };
  rec.onerror=e=>{
    if(e.error==='aborted')return;   // เกิดตอนกดหยุดฟัง ไม่ใช่ข้อผิดพลาดจริง
    const msg={
      'not-allowed':'ไม่ได้รับอนุญาตใช้ไมค์ (ต้องเป็น https หรือเปิด flag และกดอนุญาต)',
      'service-not-allowed':'ไม่ได้รับอนุญาตใช้บริการถอดเสียง',
      'no-speech':'ไม่ได้ยินเสียง ลองพูดใกล้ไมค์ขึ้น',
      'audio-capture':'ไม่พบไมโครโฟน',
      'network':'ถอดเสียงไม่ได้ ต้องมีอินเทอร์เน็ต'
    }[e.error]||('ไมค์ error: '+e.error);
    $('vheard').textContent=msg;
    if(e.error==='not-allowed'||e.error==='service-not-allowed')wantListen=false;
  };
  rec.onend=()=>{
    if(!handled&&last){handled=true;vSend(last);}   // บางเครื่องไม่ส่ง final ใช้ข้อความล่าสุดแทน
    if(wantListen)setTimeout(startListen,200);
    else $('mic').textContent='เริ่มฟัง';
  };
  try{rec.start();}catch(e){}
}

// ---------- รถ ----------
const padBtns=[['q','&#8598;'],['w','&#8593;'],['e','&#8599;'],
               ['a','&#8592;'],['x','&#9632;'],['d','&#8594;'],
               ['z','&#8601;'],['s','&#8595;'],['c','&#8600;']];
const rowBtns=[['j','&#8634; หมุนซ้าย',''],['l','หมุนขวา &#8635;',''],
               ['r','โค้งหน้าซ้าย','alt'],['t','โค้งหน้าขวา','alt'],
               ['f','โค้งหลังซ้าย','alt'],['g','โค้งหลังขวา','alt']];
let timer=null,active=null;
function sendCmd(c){fetch('/api/drive?c='+c).catch(()=>{});}
function press(c){
  if(active===c)return;
  release(false);
  active=c;
  sendCmd(c);
  timer=setInterval(()=>sendCmd(c),250);
}
function release(sendStop=true){
  if(timer){clearInterval(timer);timer=null;}
  if(active!==null&&sendStop)sendCmd('x');
  active=null;
}
function mkBtn(parent,c,label,cls){
  const b=document.createElement('button');
  b.innerHTML=label;if(cls)b.className=cls;
  if(c==='x'){
    b.onpointerdown=e=>{e.preventDefault();release(false);sendCmd('x');};
  }else{
    b.onpointerdown=e=>{e.preventDefault();b.setPointerCapture(e.pointerId);press(c);};
    b.onpointerup=()=>release();
    b.onpointercancel=()=>release();
    b.onlostpointercapture=()=>release();
  }
  b.oncontextmenu=e=>e.preventDefault();
  parent.appendChild(b);
}
padBtns.forEach(([c,l])=>mkBtn($('pad'),c,l,c==='x'?'x':''));
rowBtns.forEach(([c,l,cls])=>mkBtn($('row'),c,l,cls));
window.addEventListener('blur',()=>release());
document.addEventListener('visibilitychange',()=>{if(document.hidden)release();});

let spT=null;
function setSpeed(v){
  $('spv').textContent=v;
  clearTimeout(spT);
  spT=setTimeout(()=>fetch('/api/speed?v='+v).catch(()=>{}),80);
}
fetch('/api/speed').then(r=>r.text()).then(v=>{
  $('sp').value=v;$('spv').textContent=v;
}).catch(()=>{});

// ---------- Servo (ช่วงมุมต่อตัวมาจากบอร์ด) ----------
let CFG=[];
function clampA(i,v){return Math.max(CFG[i].min,Math.min(CFG[i].max,Math.round(v)));}
function show(i,v){
  $('a'+i).textContent=v+'°';
  $('r'+i).value=v;
  $('g'+i).value=v;
}
function sendAngle(i,v){
  v=clampA(i,v);
  show(i,v);
  fetch(`/api/servo?ch=${i}&angle=${v}`).catch(()=>{});
}
function allZero(){
  CFG.forEach((c,i)=>show(i,clampA(i,0)));
  fetch('/api/servo?ch=all&angle=0').catch(()=>{});
}
let slT={};
function sl(i,v){
  v=clampA(i,parseFloat(v));
  $('a'+i).textContent=v+'°';
  $('g'+i).value=v;
  clearTimeout(slT[i]);
  slT[i]=setTimeout(()=>sendAngle(i,v),40);
}
function goTo(i){
  const v=parseFloat($('g'+i).value);
  if(isNaN(v)){alert('กรอกตัวเลของศา');return;}
  sendAngle(i,v);
}
function step(i,dir){
  const deg=parseFloat($('d'+i).value);
  if(!(deg>0)){alert('กรอกองศาให้มากกว่า 0');return;}
  sendAngle(i,parseFloat($('r'+i).value)+dir*deg);
}
function buildCards(servos){
  CFG=servos;
  const cards=$('cards');
  cards.innerHTML='';
  servos.forEach((c,i)=>{
    cards.insertAdjacentHTML('beforeend',`
    <div class="card">
      <h2>${c.name} <span class="sub">(${c.min}° ถึง ${c.max}°)</span></h2>
      <div class="ang" id="a${i}">0°</div>
      <input type="range" id="r${i}" min="${c.min}" max="${c.max}" step="1" value="0" style="margin-top:8px"
             oninput="sl(${i},this.value)">
      <div class="pre" id="p${i}"></div>
      <div style="margin-top:8px">
        ไปที่ <input type="number" id="g${i}" value="0" min="${c.min}" max="${c.max}" step="1">
        <button class="go" onclick="goTo(${i})">ไป</button>
      </div>
      <div>
        ทีละ <input type="number" id="d${i}" value="10" min="1" max="180" step="1"> °
        <button class="pm" onclick="step(${i},-1)">&minus;</button>
        <button class="pm" onclick="step(${i},1)">+</button>
      </div>
    </div>`);
    const pre=$('p'+i);
    for(let k=0;k<5;k++){
      const v=Math.round(c.min+(c.max-c.min)*k/4);
      const b=document.createElement('button');
      b.textContent=v+'°'; if(v===0)b.className='zero';
      b.onclick=()=>sendAngle(i,v);
      pre.appendChild(b);
    }
    show(i,c.angle);
  });
}
fetch('/api/state').then(r=>r.json()).then(s=>buildCards(s.servos)).catch(()=>{});
</script></body></html>
)rawliteral";

