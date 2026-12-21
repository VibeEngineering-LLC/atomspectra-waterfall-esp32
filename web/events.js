// Feed chronological ASWH/ASWS rows before display thinning or averaging.
(function (api) {
 'use strict';
 const windows=[1,12,22], alpha=1/(3*43200), N=8192;
 // Upper Poisson tail from its first mass and the ratio of successive masses.
 // The remainder bound avoids cancellation in 1-CDF. See wf-cps-study/REPORT.md.
 function exceeds(x,m) {
  if(!(m>0) || x<=m+Math.sqrt(m))return false;
  let log=-m+x*Math.log(m);
  if(x<32){for(let j=2;j<=x;j++)log-=Math.log(j)}
  else log-=(x+.5)*Math.log(x)-x+.5*Math.log(2*Math.PI)+1/(12*x)-1/(360*x**3)+1/(1260*x**5);
  let term=Math.exp(log),sum=term;
  for(let j=x;sum<=alpha;j++){
   if(sum+term*m/(j+1-m)<=alpha)return true;
   term*=m/(j+1);
   sum+=term;
  }
  return false;
 }
 function bands(c) {
  if(!Array.isArray(c)||!c.length||!c.every(Number.isFinite))return null;
  let prior=-Infinity;
  const map=new Uint8Array(N);
  for(let k=0;k<N;k++){
   let e=0;
   for(let j=c.length-1;j>=0;j--)e=e*k+c[j];
   if(!Number.isFinite(e)||e<=prior||(!k&&e>330))return null;
   prior=e;
   map[k]=e>=330&&e<374?1:e>=579&&e<639?2:0;
  }
  return prior>=639&&map.includes(1)&&map.includes(2)?map:null;
 }
 function blank(){return {sec:0,v:[0,0,0],bins:new Float64Array(256)}}
 function add(a,b){
  a.sec+=b.sec;
  for(let j=0;j<3;j++)a.v[j]+=b.v[j];
  for(let j=0;j<256;j++)a.bins[j]+=b.bins[j];
  return a;
 }
 let log,base,tail,minute,last,active,post,map,signature,skips,reason,chosen;
 function restart(why){
  if(active)active.interrupted=true;
  if(why)skips++;
  reason=why;
  active=post=last=null;
  base=[];tail=[];minute=blank();
 }
 function reset({aggregated=false}={}){
  log=[];skips=0;signature=chosen=map=null;
  restart('');
  if(aggregated)reason='aggregated';
  render();
 }
 function check(m,end){
  // Quarantine 22 minutes before rolling observations into the 30-minute
  // baseline. No candidate or marked minute enters its own background.
  if(base.length<30){base.push(m);return}
  tail.push(m);
  if(tail.length>22){
   const old=tail.shift();
   if(!active&&!old.omit){base.shift();base.push(old)}
  }
  const flags=windows.map((n,j)=>{
   if((j&&!map)||tail.length<n)return false;
   const recent=tail.slice(-n);
   const sum=(a,k)=>a.reduce((s,b)=>s+(k?b.v[j]:b.sec),0);
   const mu=sum(base,true)*sum(recent,false)/sum(base,false);
   return exceeds(sum(recent,true),mu);
  });
  if(!flags.some(Boolean)){
   if(active){post=active;active=null}
   if(post){add(post.after,m);if(post.after.sec>=300)post=null}
   return;
  }
  if(!active){
   post=null;
   active={start:end-m.sec,peak:-1,flags:0,before:blank(),during:blank(),after:blank(),paired:false,calibrated:!!map};
   [...base,...tail.slice(0,-1)].slice(-5).forEach(x=>add(active.before,x));
   log.unshift(active);
   if(log.length>32)log.pop();
  }
  flags.forEach((hit,j)=>{
   if(hit){
    active.flags|=1<<j;
    for(const x of tail.slice(-windows[j]))x.omit=true;
   }
  });
  if(flags[1]&&flags[2])active.paired=true;
  active.end=end;
  const rate=m.v[0]/m.sec;
  if(rate>active.peak){active.peak=rate;active.peakAt=end}
  add(active.during,m);
 }
 function feed(batch,opt={}){
  if(opt.every!==1||opt.quality===false){
   restart(opt.every!==1?'sampled':'quality');render();return;
  }
  const id=JSON.stringify(opt.calibration||null);
  if(signature!==id){
   if(last)restart('cal');
   signature=id;map=bands(opt.calibration);
  }
  for(const r of batch){
   const c=r.counts;
   if(!(c instanceof Uint16Array)||c.length!==N||!Number.isInteger(r.seq)||
      !Number.isInteger(r.session)||!Number.isInteger(r.dur)||r.dur<1||r.dur>60||
      !Number.isInteger(r.end)||r.end<=0||c.includes(65535)){
    restart('quality');continue;
   }
   if(last&&r.session===last.session&&r.seq===last.seq&&r.end===last.end)continue;
   if(last&&(last.session!==r.session||r.seq!==last.seq+1||
      r.end<=last.end||Math.abs(r.end-last.end-r.dur)>1))restart('gap');
   last=r;reason='';
   for(let i=0;i<N;i++){
    minute.bins[i>>5]+=c[i];minute.v[0]+=c[i];
    if(map&&map[i])minute.v[map[i]]+=c[i];
   }
   minute.sec+=r.dur;
   // Preserve indivisible rows if the exposure does not divide 60.
   if(minute.sec>=60){check(minute,r.end);minute=blank()}
  }
  render();
 }
 function render(){
  if(typeof document==='undefined')return;
  const root=document.getElementById('wfEvents');
  if(!root)return;
  const tr=(ru,en)=>document.documentElement.lang==='en'?en:ru;
  const total=tr('Общий','Total'), cps=tr('имп/с','cps'), names=[total,'352','609'];
  const stamp=t=>new Date(t*1000).toISOString().slice(0,19).replace('T',' ');
  let d=root.querySelector('details');
  if(!d){d=document.createElement('details');root.appendChild(d)}
  const state=reason==='aggregated'?tr('Анализ отключён для объединённых строк. Выберите «Исходные».','Analysis is off for aggregated rows. Select Raw.'):
   reason==='sampled'?tr('Прорежено · анализ отключён','Sampled · analysis off'):
   reason?tr('Ожидание качественных строк','Waiting for valid rows'):
   !last?tr('Нет данных','No data'):
   base.length<30?tr('Сбор фона','Learning background')+' '+base.length+'/30':
   !tail.length?tr('Ожидание окна','Waiting for a window'):
   tr('Окна','Windows')+' '+windows.filter(n=>n<=tail.length&&(n===1||map)).join(' · ')+' '+tr('мин','min');
  const line=s=>'<div style="margin:6px 0">'+s+'</div>';
  let text='<summary style="cursor:pointer">'+tr('Изменения','Changes')+' · '+log.length+' · '+state+'</summary>';
  text+=line(tr('Только полные строки открытой записи. В памяти вкладки до 32 эпизодов. Фон за 30 мин, проверка по целым строкам каждые ≥60 с. Пороги экспериментальные.','Full rows of the open record only. Up to 32 episodes in tab memory. 30 min background, whole rows checked every ≥60 s. Experimental thresholds.'));
  text+=line((map?tr('Полосы Pb-214 и Bi-214 по текущей калибровке. Совпадение не доказывает радон.','Pb-214 and Bi-214 bands use current calibration. Coincidence does not establish radon.'):tr('Нет калибровки для обеих полос. Только общий счёт.','Bands unavailable. Total counts only.'))+' '+tr('Сбросов фона','Background resets')+' '+skips);
  if(!log.includes(chosen))chosen=null;
  const e=chosen||log[0];
  if(e){
   text+='<select style="max-width:100%" aria-label="'+tr('Журнал','Journal')+'">'+log.map((v,i)=>
    '<option '+(v===e?'selected':'')+'>'+stamp(v.start)+' UTC · '+names.filter((_,j)=>v.flags&(1<<j)).join(' + ')+'</option>').join('')+'</select>';
   text+=line((e===active?tr('Идёт','Ongoing'):e.interrupted?tr('Прервано','Interrupted'):tr('Завершено','Ended'))+' · '+e.during.sec+tr(' с',' s')+' · '+tr('Пик общего счёта','Peak total')+' '+e.peak.toFixed(2)+' '+cps+' · '+stamp(e.peakAt)+' UTC');
   if(e.paired)text+=line(tr('Обе полосы превысили пороги одновременно','Both bands crossed thresholds together'));
   const parts=[e.before,e.during,e.after],colors=['#6db8ff','#ffab64','#47d7a0'];
   const labels=[tr('До','Before'),tr('Отметка','Flagged'),tr('После','After')];
   text+=line(tr('По времени отметки, не начала физического события. 32 канала на точку, имп/с.','Relative to the flag, not the physical onset. 32 channels per point, cps.'));
   const max=Math.max(.001,...parts.map(p=>Math.max(...p.bins)/(p.sec||1)));
   text+='<svg viewBox="0 0 510 105" style="width:100%;max-width:720px;display:block">'+parts.map((p,j)=>p.sec?
    '<polyline fill="none" stroke="'+colors[j]+'" points="'+Array.from(p.bins,(x,k)=>2*k+','+(103-100*x/p.sec/max).toFixed(1)).join(' ')+'"/>':'').join('')+'</svg>';
   text+=line((e.calibrated?total+' / 352 / 609 '+tr('кэВ','keV'):total)+' · '+cps);
   text+=parts.map((p,j)=>line('<span style="color:'+colors[j]+'">'+labels[j]+'</span> · '+(p.sec?p.sec+tr(' с',' s')+' · '+p.v.slice(0,e.calibrated?3:1).map(v=>(v/p.sec).toFixed(2)).join(' / '):'—'))).join('');
  }
  d.innerHTML=text;
  const menu=d.querySelector('select');
  if(menu)menu.onchange=()=>{chosen=log[menu.selectedIndex];render()};
 }
 api.wfEvents={reset,feed,render};
 if(typeof module!=='undefined'&&module.exports)module.exports={reset,feed,exceeds,bands,state:()=>({log,base,tail,skips,reason})};
 reset();
 if(typeof document!=='undefined'&&document.readyState==='loading')document.addEventListener('DOMContentLoaded',render);
})(typeof window==='undefined'?{}:window);
