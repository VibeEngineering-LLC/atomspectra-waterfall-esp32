from pathlib import Path as P
import re
root = P(__file__).resolve().parent.parent
s=(root/"src/spectrum.rs").read_text(encoding="utf8")
s=re.sub(r"(?m)^pub fn (.*) -> (bool|u32|u64)$",r"pub fn \1 -> (result: \2)",s).replace("//@","")
p="""use vstd::prelude::*;
verus! {
pub open spec fn bounded(b:u32,n:u64) -> int {
 if b as int + n as int > 4294967295 {4294967295} else {b as int + n as int}
}
pub open spec fn sat_spec(x:u32,y:u32) -> int {
 if x as int + y as int > 4294967295 {4294967295} else {x as int + y as int}
}
pub open spec fn sum(s:Seq<u32>,n:nat) -> int decreases n {
 if n==0 { 0 } else { sum(s,(n-1) as nat) + s[n-1] as int }
}
pub open spec fn slack(b:Seq<u32>,s:Seq<u32>,n:nat) -> int decreases n {
 if n==0 { 0 } else { slack(b,s,(n-1) as nat) + (if s[n-1] == 4294967295 {b[n-1] as int} else {0int}) }
}
pub open spec fn recoverable(b:Seq<u32>,s:Seq<u32>,n:int) -> bool {
 forall |j:int| 0<=j<n ==> b[j] <= s[j] && s[j] < 4294967295
}
"""

# Include C-callable scalar bodies verbatim. Strip only the ABI and add specs.
ffi=(root/"src/lib.rs").read_text(encoding="utf8")
for name,post in {
    "pick":"if main { 1u32 } else if tmp { 2u32 } else if backup { 3u32 } else { 0u32 }",
    "calibration_order":"if 0 <= order && order < 5 { order } else { 0i32 }",
    "calibration_valid":"valid && 0 <= order && order < 5",
}.items():
    m=re.search(r'pub extern "C" fn wf_restore_'+name+r'\(([^)]+)\) -> (\w+) (\{.*?^\})',ffi,re.M|re.S)
    assert m
    s+=f"\npub fn wf_restore_{name}({m[1]}) -> (result: {m[2]})\n ensures result == ({post}),\n{m[3]}\n"
balance = (root/"verification/balance.inc").read_text(encoding="utf8")
source = p + s + balance + "\n}\nfn main(){}\n"
if __name__ == "__main__":
    import sys
    sys.stdout.buffer.write(source.encode("utf8"))
