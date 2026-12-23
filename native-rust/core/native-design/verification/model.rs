// Model for a single frame. The runner inserts the production functions above it.
fn transition(fresh: bool, previous: &mut [u32], bins: &[u32],
              totals: &mut [u64], delta: &mut [u32]) -> (r: bool)
    requires old(previous).len() == bins.len() == old(totals).len() == old(delta).len(),
    ensures
        final(previous).len() == bins.len() == final(totals).len() == final(delta).len(),
        r == (forall |j: int| 0 <= j < bins.len() ==>
            valid(fresh, old(previous)@[j], bins@[j], old(totals)@[j])),
        !r ==> (final(previous)@ =~= old(previous)@ &&
                final(totals)@ =~= old(totals)@ && final(delta)@ =~= old(delta)@),
        r ==> (forall |j: int| 0 <= j < bins.len() ==> (
            #[trigger] final(previous)@[j] == bins@[j] &&
            final(delta)@[j] == inc(fresh, old(previous)@[j], bins@[j]) &&
            final(totals)@[j] == old(totals)@[j] as int + final(delta)@[j] as int)),
{
    if validate(fresh, previous, bins, totals).is_err() { return false; }
    if !row(fresh, previous, bins, delta) { return false; }
    merge(fresh, previous, bins, totals);
    true
}

// UserReset: model Acc::clear, then process the first frame of a new spectrum.
fn user_reset(previous: &mut [u32], bins: &[u32], totals: &mut [u64],
              delta: &mut [u32]) -> (r: bool)
    requires old(previous).len() == bins.len() == old(totals).len() == old(delta).len(),
    ensures
        r,
        final(previous).len() == bins.len() == final(totals).len() == final(delta).len(),
        forall |j: int| 0 <= j < bins.len() ==> (
            #[trigger] final(previous)@[j] == bins@[j] &&
            final(delta)@[j] == bins@[j] &&
            final(totals)@[j] as int == bins@[j] as int),
{
    let mut i = 0usize;
    while i < bins.len()
        invariant
            i <= bins.len(), previous.len() == bins.len() == totals.len(),
            forall |j: int| 0 <= j < i ==> (previous@[j] == 0 && totals@[j] == 0),
        decreases bins.len() - i,
    {
        previous[i] = 0;
        totals[i] = 0;
        i += 1;
    }
    assert forall |j: int| 0 <= j < bins.len() implies
        valid(true, previous@[j], bins@[j], totals@[j]) by {
        assert(totals@[j] == 0);
    }
    transition(true, previous, bins, totals, delta)
}

// Baseline: model successful copy_from_slice and fill(0), without accumulation.
fn baseline(previous: &mut [u32], bins: &[u32], totals: &mut [u64], delta: &mut [u32])
    requires old(previous).len() == bins.len() == old(totals).len() == old(delta).len(),
    ensures
        final(previous).len() == bins.len() == final(totals).len() == final(delta).len(),
        final(totals)@ =~= old(totals)@,
        forall |j: int| 0 <= j < bins.len() ==> (
            final(previous)@[j] == bins@[j] && final(delta)@[j] == 0),
{
    let mut i = 0usize;
    while i < bins.len()
        invariant
            i <= bins.len(), previous.len() == bins.len() == delta.len(),
            forall |j: int| 0 <= j < i ==> (
                previous@[j] == bins@[j] && delta@[j] == 0),
        decreases bins.len() - i,
    {
        previous[i] = bins[i];
        delta[i] = 0;
        i += 1;
    }
}
