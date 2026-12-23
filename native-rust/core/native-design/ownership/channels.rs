// Production Rust. Verus removes only the annotation markers.
use super::Reject;

//@ spec fn inc(f:bool,p:u32,n:u32) -> int { if f {n as int} else {n as int - p as int} }
//@ spec fn valid(f:bool,p:u32,n:u32,t:u64) -> bool {
//@     0 <= inc(f,p,n) && t as int + inc(f,p,n) <= u64::MAX
//@ }

pub(super) fn validate(fresh: bool, previous: &[u32], bins: &[u32], totals: &[u64]) -> /*@ (r: @*/ Result<(), Reject> /*@ ) @*/
//@ requires previous.len()==bins.len()==totals.len(),
//@ ensures r.is_ok() == (forall |j:int| 0<=j<bins.len() ==> valid(fresh,previous@[j],bins@[j],totals@[j])),
{
    let mut i = 0usize;
    while i < bins.len()
    //@ invariant i <= bins.len(), previous.len()==bins.len()==totals.len(),
    //@     forall |j:int| 0<=j<i ==> valid(fresh,previous@[j],bins@[j],totals@[j]),
    //@ decreases bins.len()-i,
    {
        let base = if fresh { 0 } else { previous[i] };
        let delta = match bins[i].checked_sub(base) {
            None => return Err(Reject::Regression),
            Some(x) => x,
        };
        if totals[i].checked_add(delta as u64).is_none() {
            return Err(Reject::Overflow);
        }
        i += 1;
    }
    Ok(())
}

pub fn row(fresh: bool, previous: &[u32], bins: &[u32], delta: &mut [u32]) -> /*@ (r: @*/ bool /*@ ) @*/
//@ requires previous.len()==bins.len()==old(delta).len(),
//@ ensures final(delta).len()==bins.len(),
//@     r == (forall |j:int| 0<=j<bins.len() ==> 0<=inc(fresh,previous@[j],bins@[j])),
//@     r ==> (forall |j:int| 0<=j<bins.len() ==> final(delta)@[j]==inc(fresh,previous@[j],bins@[j])),
{
    let mut i = 0usize;
    while i < bins.len()
    //@ invariant i <= bins.len(), previous.len()==bins.len()==delta.len(),
    //@     forall |j:int| 0<=j<i ==> 0<=inc(fresh,previous@[j],bins@[j]),
    //@     forall |j:int| 0<=j<i ==> delta@[j]==inc(fresh,previous@[j],bins@[j]),
    //@ decreases bins.len()-i,
    {
        let prev = if fresh { 0 } else { previous[i] };
        let value = match bins[i].checked_sub(prev) {
            None => return false,
            Some(x) => x,
        };
        delta[i] = value;
        i += 1;
    }
    true
}

pub(super) fn merge(fresh: bool, previous: &mut [u32], bins: &[u32], totals: &mut [u64])
//@ requires old(previous).len()==bins.len()==old(totals).len(),
//@     forall |j:int| 0<=j<bins.len() ==> valid(fresh,old(previous)@[j],bins@[j],old(totals)@[j]),
//@ ensures final(previous).len()==bins.len()==final(totals).len(),
//@     forall |j:int| 0<=j<bins.len() ==> (final(previous)@[j]==bins@[j] &&
//@         final(totals)@[j]==old(totals)@[j] as int + inc(fresh,old(previous)@[j],bins@[j])),
{
    let mut i = 0usize;
    while i < bins.len()
    //@ invariant i <= bins.len(), previous.len()==bins.len()==totals.len(),
    //@     forall |j:int| 0<=j<bins.len() ==> valid(fresh,old(previous)@[j],bins@[j],old(totals)@[j]),
    //@     forall |j:int| 0<=j<i ==> (previous@[j]==bins@[j] &&
    //@         totals@[j]==old(totals)@[j] as int + inc(fresh,old(previous)@[j],bins@[j])),
    //@     forall |j:int| i<=j<bins.len() ==> (previous@[j]==old(previous)@[j] && totals@[j]==old(totals)@[j]),
    //@ decreases bins.len()-i,
    {
        let base = if fresh { 0 } else { previous[i] };
        let updated = totals[i] + (bins[i] - base) as u64;
        totals[i] = updated;
        previous[i] = bins[i];
        i += 1;
    }
}
