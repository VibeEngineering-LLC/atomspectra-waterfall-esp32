// Read-only quality summary. No spectrum download. Time axis for gaps is device acquisition time.
(function(g){
"use strict";
const num=Number.isFinite, now=()=>Date.now(), mib=1048576;
const names={
 gap:["Пропуск серии","Series gap"],clock:["Разрыв времени, с","Time gap, s"],
 epoch:["Смена эпохи","Epoch changed"],reboot:["Перезапуск","Reboot"],
 cal:["Изменена калибровка","Calibration changed"],sat:["Насыщение","Saturation"],
 loss:["Потери","Loss"],io:["Запись","Write"],sd:["Карта","Card"],
 stale:["Нет свежих данных","No fresh data"],usb:["Нет прибора","Disconnected"],
 full:["Нет места","Full"],bad:["Неверная строка","Invalid sample"],
 stopped:["Нет новых отсчётов","No new samples"],dev:["Смена прибора","Device changed"]
};
const data={},ts={},hold={},events=[];
let epoch,last,end,gaps=0,merged=0,min,max,ref,device,delta,changed=false,board,uptime,paint=false;
const fmt=x=>num(x)?String(x):"—";
function note(k,v){
 const t=now();hold[k]=t+60000;
 events.unshift({key:k,value:v,time:t,at:end});
 if(events.length>12)events.pop();
}
function baseline(){ref=null;delta=null;changed=false;min=max=null}
function temp(x){
 if(num(x)){min=num(min)?Math.min(min,x):x;max=num(max)?Math.max(max,x):x}
}
function series(r){
 if(!r||!num(r.epoch)||!num(r.first_seq)||!Array.isArray(r.samples))return;
 if(epoch!==r.epoch){
  if(num(epoch)){note("epoch",r.epoch);baseline()}
  epoch=r.epoch;last=end=null;gaps=merged=0;ts.sample=null;
 }
 const before=last;
 r.samples.forEach((a,i)=>{
  const seq=r.first_seq+i;
  if(num(last)&&seq<=last)return;
  if(!Array.isArray(a)||!num(a[0])||!num(a[1])||a[1]<=0||!num(a[2])||a[2]<0){note("bad",seq);return}
  const missing=num(last)?seq-last-1:0;
  if(missing>0){gaps+=missing;note("gap",missing)}
  else if(num(end)&&a[0]-a[1]!==end){gaps++;note("clock",a[0]-a[1]-end)}
  if(a[1]>1)merged++; // Combined sweeps still carry their counts.
  last=seq;end=a[0];temp(a[3]);
 });
 if(num(last)&&last!==before&&last+1===r.next_seq)ts.sample=now();
 refresh();
}
function validCal(m){
 return !!(m?.calib_set&&Array.isArray(m.calib)&&m.calib.length>=2&&m.calib.every(num)&&
  num(m.channels)&&m.channels>1&&typeof g.calMono==="function"&&g.calMono(m.calib,m.channels));
}
const metrics={
 meta:{loss:["usb_rx_err","rx_ring_drops","hist_drop"]},
 status:{loss:["dev_resets","sweep_missed"]},
 system:{sd:["sd_errors"]},
 waterfall:{sat:["sat_rows","sat_lost"],loss:["rows_lost","tail_lost","seg_lost"],io:["write_errors","fsync_errors","seg_open_fail","fin_err"]}
};
function ingest(k,r){
 if(!r){ts[k]=null;refresh();return}
 const prev=data[k]||{};
 data[k]=r;ts[k]=now();
 if(k==="status"){
  if((num(board)&&num(r.boot_count)&&board!==r.boot_count)||(num(uptime)&&r.uptime_s<uptime)){
   note("reboot",r.boot_count);ts.sample=null;
  }
  board=r.boot_count;uptime=r.uptime_s;
 }
 if(k==="meta"){
  if(device&&r.serial&&device!==r.serial){note("dev");baseline()}
  if(r.serial)device=r.serial;
  temp(r.t1);
  if(validCal(r)){
   if(!ref)ref=r.calib.slice();
   const x=Math.floor(r.channels/2);
   delta=g.calE(r.calib,x)-g.calE(ref,x);
   const diff=JSON.stringify(r.calib)!==JSON.stringify(ref);
   if(diff!==changed)note("cal",delta.toFixed(2));
   changed=diff;
  }else delta=null;
 }
 for(const [reason,keys] of Object.entries(metrics[k])){
  const rising=keys.filter(key=>num(prev[key])&&num(r[key])&&r[key]>prev[key]);
  if(rising.length)note(reason,rising.join(", "));
 }
 refresh();
}
function snapshot(){
 const t=now(),issues=Object.keys(hold).filter(k=>hold[k]>t);
 const recent=(k,ms=75000)=>num(ts[k])&&t-ts[k]<ms?data[k]:null;
 const a=recent("status"),s=recent("system"),w=recent("waterfall"),m=recent("meta",15000);
 if(!a||!s||!w||!m||!num(epoch)||!num(a.boot_count)||!num(w.rows_lost)||!num(w.sat_rows)||!num(w.write_errors)||!num(s.sd_errors))issues.push("stale");
 if(a&&a.analyzer_connected!==true)issues.push("usb");
 if(!num(ts.sample)||t-ts.sample>15000)issues.push("stopped");
 if(s&&s.sd_state!=="ready"&&!issues.includes("sd"))issues.push("sd");
 if(w?.flash_full||(s?.sd_state==="ready"&&num(s.sd_free)&&s.sd_free<=2*mib))issues.push("full");
 return {ok:!issues.length,issues,calibrated:!!a?.analyzer_connected&&validCal(m),epoch,history:events.slice(),gaps,merged,
  temperature:a?.analyzer_connected?m?.t1:null,min,max,delta:m?delta:null,changed,meta:m,status:a,system:s,waterfall:w};
}
const host=g.document?.getElementById("wf-quality");
function refresh(){
 if(!host||paint)return;
 paint=true;g.requestAnimationFrame(()=>{paint=false;render()});
}
function render(){
 const en=g.document.documentElement.lang==="en",tr=(ru,eng)=>en?eng:ru,label=k=>names[k][+en];
 const q=snapshot(),a=q.status||{},s=q.system||{},w=q.waterfall||{},m=q.meta||{};
 const title=tr("Качество измерений","Measurement quality");
 if(!host.children.length){
  host.classList.add("panel");
  host.innerHTML='<div class="ttl"></div><div style="display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,230px),1fr));gap:12px;font-size:12px;line-height:1.6"></div><details style="margin-top:12px;font-size:12px"><summary style="cursor:pointer"></summary><div style="line-height:1.75"></div></details>';
 }
 const [head,grid,details]=host.children;
 head.textContent=title+" · "+(q.ok?tr("без новых сбоев","no new faults"):[...new Set(q.issues.map(label))].join(" · "));
 head.style.color=q.ok?"var(--accent)":"#f0bf67";
 const pair=(x,y)=>fmt(x)+" / "+fmt(y);
 const parts=[
  [tr("Температура T1","Temperature T1"),fmt(q.temperature)+" °C · min/max "+pair(min,max)],
  [tr("Калибровка","Calibration"),q.calibrated?(changed?tr("изменена","changed"):tr("без изменений","unchanged"))+" · ΔE["+Math.floor(m.channels/2)+"] "+delta.toFixed(2)+tr(" кэВ"," keV"):tr("нет данных","unavailable")],
  [tr("Пропуски / объединённые замеры","Gaps / merged samples"),num(epoch)?pair(gaps,merged):"—"],
  [tr("Потери строк / насыщение","Rows lost / saturated"),pair(w.rows_lost,w.sat_rows)],
  [tr("Ошибки записи / fsync","Write / fsync errors"),pair(w.write_errors,w.fsync_errors)],
  [tr("microSD · свободно / всего","microSD · free / total"),s.sd_state==="ready"&&num(s.sd_free)&&num(s.sd_total)?pair(Math.floor(s.sd_free/mib),Math.floor(s.sd_total/mib))+tr(" МиБ"," MiB"):s.sd_state||"—"],
  [tr("Ошибки SD / копии за запуск","SD errors / copies this boot"),pair(s.sd_errors,s.sd_copied)],
  [tr("Загрузка / незакрытые сегменты","Boot / unclosed segments"),pair(a.boot_count,w.unclosed_at_start)+" · "+(a.reset_reason||"—")],
  [tr("Запись / сеанс","Recording / session"),(typeof w.recording==="boolean"?(w.recording?tr("идёт","active"):tr("остановлена","stopped")):"—")+" · "+fmt(w.rec_session)]
 ];
 grid.replaceChildren(...parts.map(([k,v])=>{
  const el=document.createElement("div"),val=document.createElement("div");
  el.style.color="#a3afa3";el.textContent=k;val.style.color="var(--txt)";val.textContent=v;el.append(val);return el;
 }));
 details.firstChild.textContent=tr("Журнал вкладки","Tab history")+" · "+events.length;
 const info=details.lastChild;info.style.whiteSpace="pre-line";
 info.textContent=tr("Последние 12 событий. Предупреждения действуют 60 с. ΔE от первой калибровки эпохи. Физический дрейф пиков не измеряется.","Last 12 events. Alerts last 60 s. ΔE from the first calibration of this epoch. Physical peak drift is not measured.")+"\n"+
 events.map(e=>new Date(e.time).toLocaleTimeString()+" · "+label(e.key)+" "+(e.value??"")+(num(e.at)?" · t="+e.at+" s":"")).join("\n");
}
g.WFQuality={snapshot,series};
for(const k of Object.keys(metrics))g.WFQuality[k]=r=>ingest(k,r);
if(!host)return;
new MutationObserver(refresh).observe(document.documentElement,{attributes:true,attributeFilter:["lang"]});
async function poll(){
 if(!document.hidden){
  for(const [k,path] of [["status","status"],["system","system"],["waterfall","waterfall/status"]]){
   if(document.hidden)break;
   const control=new AbortController(),timer=setTimeout(()=>control.abort(),8000);
   try{
    const reply=await fetch("/api/"+path,{cache:"no-store",signal:control.signal});
    if(!reply.ok)throw Error();
    ingest(k,await reply.json());
   }catch(_){ingest(k,null)}
   finally{clearTimeout(timer)}
  }
 }
 refresh();setTimeout(poll,30000);
}
refresh();setTimeout(poll,1500);
})(window);
