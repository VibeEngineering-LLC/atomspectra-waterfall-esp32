// All production code below also runs through Verus. Lines beginning
// with //@ contain proof annotations stripped by rustc as comments.
pub fn sat(x: u32, y: u32) -> u32
//@ ensures sat_spec(x, y) == result, result >= x, result >= y,
{
    if y > u32::MAX - x { u32::MAX } else { x + y }
}

pub fn clamp(n: u64) -> u32
//@ ensures result as int == if n > 4294967295 { 4294967295int } else { n as int },
{
    if n > u32::MAX as u64 { u32::MAX } else { n as u32 }
}

pub fn defer(total: u64, previous: u64, fresh: bool) -> bool
//@ ensures result == (!fresh && total >= previous),
{
    !fresh && total >= previous
}

pub fn time_reset(base: u32, shown: u32, now: u32, fresh: bool) -> bool
//@ ensures result == (fresh && shown >= base && (now as int) + 5 < shown as int - base as int && (now as int) < (shown as int - base as int) / 2),
{
    if !fresh || shown < base { return false; }
    let elapsed = shown - base;
    (now as u64) + 5 < elapsed as u64 && now < elapsed / 2
}

pub fn time(base: u32, shown: u32, valid: bool, fresh: bool, now: u32, drops: u32) -> u32
//@ ensures result >= base,
{
    let prev = if valid && shown >= base { shown - base } else { 0 };
    let expected = sat(sat(prev, 1), drops);
    let delta = if fresh {
        if valid && (now as u64) + 5 >= prev as u64 && now < expected { expected } else { now }
    } else if valid { expected } else { 1 };
    sat(base, delta)
}

pub fn total(dev: &[u32]) -> u64
//@ requires dev.len() == 8192,
//@ ensures result as int == sum(dev@, dev.len() as nat), result <= 35184372080640,
{
    let mut n = 0u64;
    let mut i = 0usize;
    while i < dev.len()
    //@ invariant i <= dev.len() == 8192, n as int == sum(dev@, i as nat), n <= i * 4294967295,
    //@ decreases dev.len() - i,
    {
        //@ assert(sum(dev@, (i+1) as nat) == sum(dev@, i as nat) + dev@[i as int]);
        n += dev[i] as u64;
        i += 1;
    }
    n
}

// No mutation until the reset decision is known for the entire vector.
pub fn drops(base: &[u32], shown: &[u32], dev: &[u32]) -> bool
//@ requires base.len() == shown.len() == dev.len() == 8192,
//@ ensures result == (exists |j:int| 0 <= j < 8192 && sat_spec(base@[j],dev@[j]) < shown@[j]),
{
    let mut i = 0usize;
    while i < base.len()
    //@ invariant i <= base.len() == shown.len() == dev.len() == 8192,
    //@ forall |j:int| 0 <= j < i ==> sat_spec(base@[j],dev@[j]) >= shown@[j],
    //@ decreases base.len() - i,
    {
        if sat(base[i], dev[i]) < shown[i] {
            //@ assert(sat_spec(base@[i as int],dev@[i as int]) < shown@[i as int]);
            return true;
        }
        i += 1;
    }
    false
}

pub fn publish(base: &mut [u32], shown: &mut [u32], dev: &[u32], force: bool) -> bool
//@ requires old(base).len() == old(shown).len() == dev.len() == 8192,
//@ ensures final(base).len() == final(shown).len() == 8192,
//@ result == (force || exists |j:int| 0 <= j < 8192 && sat_spec(old(base)@[j],dev@[j]) < old(shown)@[j]),
//@ forall |j:int| 0 <= j < 8192 ==> (final(base)@[j] == (if result { old(shown)@[j] } else { old(base)@[j] }) && final(shown)@[j] == sat_spec(final(base)@[j],dev@[j]) && final(shown)@[j] >= old(shown)@[j]),
//@ !force && (forall |j:int| 0 <= j < 8192 ==> sat_spec(old(base)@[j],dev@[j]) == old(shown)@[j])
//@     ==> (!result && final(base)@ =~= old(base)@ && final(shown)@ =~= old(shown)@),
{
    let fold = force || drops(base, shown, dev);
    let mut i = 0usize;
    while i < base.len()
    //@ invariant i <= base.len() == shown.len() == dev.len() == 8192,
    //@ fold == (force || exists |j:int| 0 <= j < 8192 && sat_spec(old(base)@[j],dev@[j]) < old(shown)@[j]),
    //@ forall |j:int| 0 <= j < i ==> (base@[j] == (if fold { old(shown)@[j] } else { old(base)@[j] }) && shown@[j] == sat_spec(base@[j],dev@[j]) && shown@[j] >= old(shown)@[j]),
    //@ forall |j:int| i <= j < 8192 ==> (base@[j] == old(base)@[j] && shown@[j] == old(shown)@[j]),
    //@ decreases base.len() - i,
    {
        if fold { base[i] = shown[i]; }
        let merged = sat(base[i], dev[i]);
        //@ assert(merged >= old(shown)@[i as int]);
        shown[i] = merged;
        i += 1;
    }
    fold
}

pub fn legacy(base: &[u32], shown: &[u32]) -> u64
//@ requires base.len() == shown.len() == 8192,
//@ ensures result <= 35184372080640,
//@ result as int == if recoverable(base@,shown@,8192) { sum(shown@,8192) - sum(base@,8192) } else { 0int },
{
    let mut n = 0u64;
    let mut i = 0usize;
    while i < base.len()
    //@ invariant i <= base.len() == shown.len() == 8192, n <= i * 4294967295,
    //@ recoverable(base@,shown@,i as int), n as int == sum(shown@,i as nat) - sum(base@,i as nat),
    //@ decreases base.len() - i,
    {
        if shown[i] == u32::MAX || shown[i] < base[i] {
            //@ assert(!recoverable(base@,shown@,8192));
            return 0;
        }
        //@ assert(sum(shown@,(i+1) as nat) == sum(shown@,i as nat) + shown@[i as int]);
        //@ assert(sum(base@,(i+1) as nat) == sum(base@,i as nat) + base@[i as int]);
        n += (shown[i] - base[i]) as u64;
        i += 1;
    }
    n
}

pub fn restore(base: &mut [u32], shown: &[u32], saved: &[u32], st: u32, dt: u32, sc: u32, dc: u32, paired: bool) -> bool
//@ requires old(base).len() == shown.len() == saved.len() == 8192,
//@ ensures result == (sc <= dc && (paired || (st <= dt && forall |j:int| 0 <= j < 8192 ==> saved@[j] <= shown@[j]))),
//@ final(base).len() == 8192, forall |j:int| 0 <= j < 8192 ==> final(base)@[j] == (if result { saved@[j] } else { old(base)@[j] }),
{
    if sc > dc || (!paired && st > dt) { return false; }
    let mut i = 0usize;
    if !paired {
        while i < base.len()
        //@ invariant i <= base.len() == shown.len() == saved.len() == 8192, base@ == old(base)@, !paired, st <= dt, sc <= dc,
        //@ forall |j:int| 0 <= j < i ==> saved@[j] <= shown@[j],
        //@ decreases base.len() - i,
        {
            if saved[i] > shown[i] { return false; }
            i += 1;
        }
    }
    i = 0;
    while i < base.len()
    //@ invariant i <= base.len() == saved.len() == 8192, sc <= dc,
    //@ paired || (st <= dt && forall |j:int| 0 <= j < 8192 ==> saved@[j] <= shown@[j]),
    //@ forall |j:int| 0 <= j < i ==> base@[j] == saved@[j],
    //@ forall |j:int| i <= j < 8192 ==> base@[j] == old(base)@[j],
    //@ decreases base.len() - i,
    {
        base[i] = saved[i];
        i += 1;
    }
    true
}


pub fn read_action(ok: bool, io_error: bool, retried: bool) -> u32
//@ ensures result == (if ok { 1int } else if !io_error { 0int } else if retried { 3int } else { 2int }),
//@ !ok && io_error && retried ==> result == 3,
{
    if ok { 1 } else if !io_error { 0 } else if retried { 3 } else { 2 }
}

pub fn epoch(saved: u64, expected: u64) -> bool
//@ ensures result == (saved == expected),
{
    saved == expected
}

pub fn prior(base: &[u32], shown: &[u32], exact: bool, saved: u64) -> u64
//@ requires base.len() == shown.len() == 8192, exact ==> saved <= 35184372080640,
//@ ensures result <= 35184372080640,
//@ result as int == if exact { saved as int } else if recoverable(base@,shown@,8192) { sum(shown@,8192) - sum(base@,8192) } else { 0int },
{
    if exact { saved } else { legacy(base, shown) }
}

pub fn counter(base: u32, shown: u32, total: u64, fold: bool) -> u32
//@ ensures result as int == bounded(if fold { shown } else { base },total),
//@ fold || shown <= base as int + total as int ==> result >= shown,
{
    let b = if fold { shown } else { base };
    sat(b, clamp(total))
}

pub fn forced(total: u64, previous: u64, base: u32, shown: u32, now: u32, fresh: bool) -> bool
//@ ensures result == (total < previous || (fresh && shown >= base && (now as int) + 5 < shown as int - base as int && (now as int) < (shown as int - base as int) / 2)),
{
    total < previous || time_reset(base, shown, now, fresh)
}

// For an unsaturated display the only possible contribution is shown - base.
// At MAX the device may contribute anything from MAX - base to MAX inclusive.
// The extra capacity on that channel is exactly base. All sums fit in u64.
pub fn pair_valid(base: &[u32], shown: &[u32], bc: u32, sc: u32, exact: bool, saved: u64) -> bool
//@ requires base.len() == shown.len() == 8192,
//@ ensures result == ((forall |j:int| 0 <= j < 8192 ==> base@[j] <= shown@[j]) && bc <= sc &&
//@ bc as int == (if sum(base@,8192) > 4294967295 {4294967295int} else {sum(base@,8192)}) &&
//@ sc as int == (if sum(shown@,8192) > 4294967295 {4294967295int} else {sum(shown@,8192)}) &&
//@ (!exact || (sc as int == bounded(bc,saved) && sum(shown@,8192) - sum(base@,8192) <= saved as int &&
//@ saved as int <= sum(shown@,8192) - sum(base@,8192) + slack(base@,shown@,8192)))),
//@ result && exact ==> sc <= bc as int + saved as int,
{
    if bc > sc { return false; }
    let mut bs = 0u64;
    let mut ss = 0u64;
    let mut extra = 0u64;
    let mut i = 0usize;
    while i < base.len()
    //@ invariant i <= base.len() == shown.len() == 8192, bc <= sc,
    //@ bs as int == sum(base@,i as nat), ss as int == sum(shown@,i as nat),
    //@ extra as int == slack(base@,shown@,i as nat), extra <= bs <= ss <= i * 4294967295,
    //@ forall |j:int| 0 <= j < i ==> base@[j] <= shown@[j],
    //@ decreases base.len() - i,
    {
        let b = base[i];
        let s = shown[i];
        if b > s { return false; }
        //@ assert(sum(base@,(i+1) as nat) == bs + b);
        //@ assert(sum(shown@,(i+1) as nat) == ss + s);
        //@ assert(slack(base@,shown@,(i+1) as nat) == extra + (if s == u32::MAX { b as int } else { 0int }));
        bs += b as u64;
        ss += s as u64;
        if s == u32::MAX { extra += b as u64; }
        i += 1;
    }
    if clamp(bs) != bc || clamp(ss) != sc { return false; }
    let low = ss - bs;
    !exact || (sc == counter(bc, sc, saved, false) && saved >= low && saved <= low + extra)
}
