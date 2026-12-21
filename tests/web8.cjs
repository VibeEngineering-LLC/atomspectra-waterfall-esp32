"use strict";
const assert=require("node:assert/strict"),{crc32}=require("node:zlib");
const html=require("node:fs").readFileSync(require("node:path").join(__dirname,"../web/waterfall.html"),"utf8");
for(const m of html.matchAll(/<script>([\s\S]*?)<\/script>/g))new Function(m[1]);
const {wfStitch7,wfArchive7,wfSdParse}=new Function(
 "const wfCacheEpoch=0,wfGetFile=async()=>null,wfPutFile=async()=>{};"+
 html.slice(html.indexOf("function wfSdParse"),html.indexOf("async function wfSdRaw"))+
 html.slice(html.indexOf("function wfStitch7"),html.indexOf("async function downloadArchive"))+
 "return {wfStitch7,wfArchive7,wfSdParse}")();
function pack(magic,n,...fields){
 const b=Buffer.alloc(n);
 b.write(magic);
 for(const [k,x] of fields)if(typeof x==="bigint")b.writeBigUInt64LE(x,k);else b.writeUInt32LE(x,k);
 return b;
}
function seal(b){b.writeUInt32LE(crc32(b.subarray(0,-4)),b.length-4);return b}
const asAB=b=>b.buffer.slice(b.byteOffset,b.byteOffset+b.byteLength);
function native(major,idx,tlv=Buffer.alloc(0),duration=1000000n){
 const record_id=String(idx).padStart(32,"0"),session=idx,seq=1;
 const j=Buffer.from(JSON.stringify({kind:"segment",source:"native",record_id,serial:"dev",calibration:[0,1]}));
 const h=pack("ASW"+major,32,[4,0x40000+major],[8,j.length],[12,8192],[16,31]);
 const sum=crc32(j,crc32(h.subarray(0,28)));h.writeUInt32LE(sum,28);
 const first=BigInt(128+j.length);
 const ck=(flag,end)=>seal(pack("CKP"+major,48,[4,flag],[8,BigInt(flag)],[16,BigInt(flag)],[24,end],[32,flag?first:0n],[40,sum]));
 const blk=seal(pack("BLK"+major,32));
 const row=pack("ROW"+major,48+8192+tlv.length,[16,17000000000000000n],[24,duration],[32,session],[36,seq],[40,1+(tlv.length<<16)]);
 row.writeUInt32LE(row.length,4);row[44]=9;tlv.copy(row,44+8192);seal(row);
 const end=first+BigInt(blk.length+row.length);
 const state=seal(pack("STA"+major,76,[4,76],[8,sum],[12,1n],[20,1n],[28,end],[36,first],[44,session],[48,seq],[52,1],[60,session],[64,seq],[68,seq]));
 const b=Buffer.concat([h,j,ck(0,first),Buffer.alloc(48),blk,row,state,ck(1,end)]);
 return {b,e:{session,idx,record_id,bytes:b.length,rows:1,first_seq:seq,format:major,clean:true,finalized:true,name:"seg_"+idx+".aswf",t_first:1700000000+idx},tlv};
}
// Standard fields from SPEC-v8 control example. Include an opaque optional field.
const t=Buffer.from("010010000000000000e04b400000000000d04240020004000000003e0b0004000000a0400c0004000000803e0d000400000080400e000800c034e2f068653c000f00040000004040100004000000164311000400000000401200040000003e44130004000000003f140001000115000200abcd","hex");
const a=native(7,1),b=native(8,2,t),c=native(8,3);
function stitch(...list){
 const w=wfStitch7();
 for(const {e,b} of list)w.add(e,asAB(b));
 return w.finish();
}
async function verify(blob,list,major){
 const b=Buffer.from(await blob.arrayBuffer()),tail=b.subarray(-40);
 assert.equal(b.toString("ascii",0,4),"ASW"+major);
 assert.equal(b.readUInt32LE(4),65536+major);
 assert.equal(tail.toString("ascii",0,4),"END"+major);
 const index=b.subarray(Number(tail.readBigUInt64LE(16)),-40);
 assert.equal(index.length,8*list.length);
 assert.equal(crc32(index),tail.readUInt32LE(24));
 assert.equal(crc32(tail.subarray(0,-4)),tail.readUInt32LE(36));
 let p=32+b.readUInt32LE(8);
 assert.equal(crc32(b.subarray(32,p),crc32(b.subarray(0,28))),b.readUInt32LE(28));
 assert.equal(b.readUInt32LE(28),tail.readUInt32LE(28));
 for(const [i,{tlv}] of list.entries()){
  assert.equal(index.readBigUInt64LE(i*8),BigInt(p));
  const r=b.subarray(p,p+b.readUInt32LE(p+4));
  assert.equal(r.toString("ascii",0,4),"ROW"+major);
  assert.equal(r.readBigUInt64LE(8),BigInt(i));
  assert.equal(r[44],9);
  assert.deepEqual(r.subarray(44+8192,-4),tlv);
  assert.equal(crc32(r.subarray(0,-4)),r.readUInt32LE(r.length-4));
  p+=r.length;
 }
 assert.equal(p,b.length-40-index.length);
}
(async()=>{
 for(const list of [[a],[b],[c],[a,b],[b,a],[a,b,c]])await verify(stitch(...list),list,Math.max(...list.map(x=>x.e.format)));
 const r=wfSdParse({...b.e,archiveOnly:true,format:undefined},asAB(b.b)).rows[0];
 assert.equal(r.payload.length,8192);assert.equal(r.values[12],.25);
 const ambiguous=native(7,4,t);
 await verify(stitch(ambiguous),[ambiguous],7);
 for(const pair of [[ambiguous,b],[b,ambiguous]])assert.throws(()=>stitch(...pair),/cannot be converted/);
 for(const bytes of ["0b8004000000a040","1200040000000000","0d00040000008040","0c0004000000c07f","0c000400000080bf","150003000102","15800000","02000400000000000b0004000000a040"])
  assert.throws(()=>stitch(native(8,5,Buffer.from(bytes,"hex"))));
 assert.throws(()=>stitch(native(8,5,t,0n)),/duration/);
 const bad=native(8,5);bad.b[3]=55;assert.throws(()=>stitch(bad),/profile/);
 const request=async u=>new Response(u==="/api/waterfall/segments"?JSON.stringify([a.e]):
  u.includes("action=segments")?JSON.stringify({ok:true,state:"ready",files:[{name:"WF_20240101_000000_S0000000002_12345678_seg_0000000002.aswf",bytes:b.b.length}]}):
  u.includes("storage")?b.b:a.b);
 await verify((await wfArchive7("aswf",request,()=>{})).file,[a,b],8);
 const xml=await (await wfArchive7("n42",request,()=>{})).file.text();
 assert.equal(xml.match(/<Remark>/g).length,1);
 assert.match(xml,/doseRate_uSv_h=0.125 doseRateSigma_pct=5 energyCompensatedDoseRate_uSv_h=0.25 energyCompensatedDoseRateSigma_pct=4/);
 assert.equal(xml.match(/>9 0 8191<\/ChannelData>/g).length,2);
 console.log("PASS native v7/v8, mixed, TLV validation, CRC, SD + Flash, N42");
})().catch(e=>{console.error(e);process.exitCode=1});
if(process.argv[2]){
 const buf=require("fs").readFileSync(process.argv[2]);
 let i=0;
 const join=wfStitch7(row=>{
  assert.equal(row.major,8);assert.equal(row.seq,i);assert.equal(row.durationUs,5000000n);
  if(i%3!==2)assert.equal(row.values[i%3?2:12],i/8);
  else assert.equal(row.values,null);
  i++;
 });
 join.add({idx:0,session:1,finalized:true,bytes:buf.length},asAB(buf));
 assert.equal(i,520);assert(join.finish().size>0);
 console.log("PASS C SDK to Web, 520 interval doses and sequences");
}
