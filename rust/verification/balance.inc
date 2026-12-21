pub open spec fn excess(r:int, n:int) -> int { if n > r { n-r } else { 0 } }
pub open spec fn lost(b:Seq<u32>, d:Seq<u32>, n:nat) -> int
    decreases n
{
    if n==0 { 0 } else {
        lost(b,d,(n-1) as nat) + excess(4294967295 - b[n-1] as int, d[n-1] as int)
    }
}

pub proof fn balance(b:Seq<u32>, s:Seq<u32>, d:Seq<u32>, n:nat)
    requires n <= b.len(), n <= s.len(), n <= d.len(),
        forall |j:int| 0 <= j < n ==> s[j] == sat_spec(b[j],d[j]),
    ensures
        sum(s,n) + lost(b,d,n) == sum(b,n) + sum(d,n),
        lost(b,d,n) >= 0,
        (forall |j:int| 0 <= j < n ==> b[j] as int + d[j] as int <= 4294967295) ==> lost(b,d,n) == 0,
    decreases n
{
    if n > 0 {
        balance(b,s,d,(n-1) as nat);
        assert(s[n-1] == sat_spec(b[n-1],d[n-1]));
    }
}

pub fn checked_publish(base:&mut [u32], shown:&mut [u32], dev:&[u32], force:bool) -> (fold:bool)
    requires old(base).len() == 8192, old(shown).len() == 8192, dev.len() == 8192,
    ensures
        sum(final(shown)@,8192) + lost(final(base)@,dev@,8192)
          == (if fold {sum(old(shown)@,8192)} else {sum(old(base)@,8192)}) + sum(dev@,8192),
        (forall |j:int| 0 <= j < 8192 ==> final(base)@[j] as int + dev@[j] as int <= 4294967295)
          ==> lost(final(base)@,dev@,8192)==0,
{
    let fold=publish(base,shown,dev,force);
    proof {
        balance(base@,shown@,dev@,8192);
        if fold { assert(base@ =~= old(shown)@); }
        else { assert(base@ =~= old(base)@); }
    }
    fold
}

pub fn checked_replay(base:&mut [u32], shown:&mut [u32], saved:&[u32], dev:&[u32],
    bc:u32, sc:u32, recorded:u64, bt:u32, st:u32, now:u32) -> (accepted:bool)
    requires old(base).len() == 8192, old(shown).len() == 8192, saved.len() == 8192, dev.len() == 8192,
        !(st >= bt && (now as int) + 5 < st as int - bt as int && (now as int) < (st as int - bt as int) / 2), recorded <= 35184372080640, recorded as int == sum(dev@,8192),
        forall |i:int| 0 <= i < 8192 ==> old(shown)@[i] == sat_spec(saved@[i], dev@[i]),
    ensures final(shown)@ =~= old(shown)@,
        accepted ==> final(base)@ =~= saved@,
        !accepted ==> final(base)@ =~= old(base)@,
{
    if !pair_valid(saved,shown,bc,sc,true,recorded) {return false;}
    let restored=restore(base,shown,saved,bt,st,bc,sc,true);
    assert(restored);
    assert(base@ =~= saved@);
    let previous=prior(base,shown,true,recorded);
    let current=total(dev);
    let reset=forced(current,previous,bt,st,now,true);
    assert(!reset);
    let fold=publish(base,shown,dev,reset);
    assert(!fold);
    let result=counter(bc,sc,current,fold);
    assert(result==sc);
    true
}
