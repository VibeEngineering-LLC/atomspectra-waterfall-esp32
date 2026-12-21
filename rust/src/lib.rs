#![cfg_attr(target_arch = "xtensa", no_std)]
// C owns snapshot storage. Computation borrows only the named u32 spans.
#[no_mangle]
pub extern "C" fn wf_restore_pick(main: bool, tmp: bool, backup: bool) -> u32 {
    if main { 1 } else if tmp { 2 } else if backup { 3 } else { 0 }
}
#[no_mangle]
pub extern "C" fn wf_restore_calibration_order(order: i32) -> i32 {
    if 0 <= order && order < 5 { order } else { 0 }
}
#[no_mangle]
pub extern "C" fn wf_restore_calibration_valid(order: i32, valid: bool) -> bool {
    valid && (0 <= order && order < 5)
}
#[cfg(target_arch = "xtensa")]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! { loop {} }
#[cfg(test)]
mod tests {
 use super::*;
 #[test] fn priority() {
  for m in [false,true] { for t in [false,true] { for b in [false,true] {
   assert_eq!(wf_restore_pick(m,t,b), if m {1} else if t {2} else if b {3} else {0});
  }}}
 }
 #[test] fn sanitize() {
  for n in [i32::MIN,-1,0,1,4,5,i32::MAX] {
   assert_eq!(wf_restore_calibration_order(n), if n>=0 && n<5 {n} else {0});
   assert_eq!(wf_restore_calibration_valid(n,true), n>=0 && n<5);
   assert!(!wf_restore_calibration_valid(n,false));
  }
 }
}

#[cfg(kani)]
#[path = "../verification/kani.rs"]
mod kani_checks;
mod spectrum;

// SAFETY contract for all pointer entries in this file:
// arrays have 8192 initialized, aligned u32, live throughout each call.
// No mutable span aliases another argument. The CDC task owns staging,
// the caller holds SPEC while mutating any published span. No references
// to C memory survive a call. No heap allocation or transfer of ownership.
const CHANNELS: usize = 8192;

#[no_mangle]
pub unsafe extern "C" fn wf_total(dev: *const u32) -> u64 {
    spectrum::total(core::slice::from_raw_parts(dev, CHANNELS))
}

#[no_mangle]
pub extern "C" fn wf_defer(total: u64, previous: u64, fresh: bool) -> bool {
    spectrum::defer(total, previous, fresh)
}

#[no_mangle]
pub unsafe extern "C" fn wf_commit(
    base: *mut u32, shown: *mut u32, dev: *const u32,
    total: u64, previous: u64, fresh: bool, now: u32,
    base_time: *mut u32, shown_time: u32, base_count: *mut u32, shown_count: *mut u32,
) -> bool {
    let force = spectrum::forced(total, previous, *base_time, shown_time, now, fresh);
    let fold = spectrum::publish(
        core::slice::from_raw_parts_mut(base, CHANNELS),
        core::slice::from_raw_parts_mut(shown, CHANNELS),
        core::slice::from_raw_parts(dev, CHANNELS), force,
    );
    let count = wf_counter(*base_count, *shown_count, total, fold);
    if fold {
        *base_time = shown_time;
        *base_count = *shown_count;
    }
    *shown_count = count;
    fold
}

#[no_mangle]
pub extern "C" fn wf_time(base: u32, shown: u32, valid: bool, fresh: bool, now: u32, drops: u32) -> u32 {
    spectrum::time(base, shown, valid, fresh, now, drops)
}

#[no_mangle]
pub unsafe extern "C" fn wf_legacy_total(base: *const u32, shown: *const u32) -> u64 {
    spectrum::legacy(
        core::slice::from_raw_parts(base, CHANNELS),
        core::slice::from_raw_parts(shown, CHANNELS),
    )
}

#[no_mangle]
pub unsafe extern "C" fn wf_restore_base(
    base: *mut u32, shown: *const u32, saved: *const u32,
    saved_time: u32, shown_time: u32, saved_count: u32, shown_count: u32, paired: bool,
) -> bool {
    spectrum::restore(
        core::slice::from_raw_parts_mut(base, CHANNELS),
        core::slice::from_raw_parts(shown, CHANNELS),
        core::slice::from_raw_parts(saved, CHANNELS),
        saved_time, shown_time, saved_count, shown_count, paired,
    )
}

#[no_mangle]
pub extern "C" fn wf_counter(base: u32, shown: u32, total: u64, fold: bool) -> u32 {
    spectrum::counter(base, shown, total, fold)
}

#[no_mangle]
pub extern "C" fn wf_read_action(ok: bool, io_error: bool, retried: bool) -> u32 {
    spectrum::read_action(ok, io_error, retried)
}

#[no_mangle]
pub extern "C" fn wf_epoch(saved: u64, expected: u64) -> bool {
    spectrum::epoch(saved, expected)
}

#[no_mangle]
pub unsafe extern "C" fn wf_prior(base: *const u32, shown: *const u32, exact: bool, saved: u64) -> u64 {
    spectrum::prior(
        core::slice::from_raw_parts(base, CHANNELS),
        core::slice::from_raw_parts(shown, CHANNELS),
        exact, saved,
    )
}

#[no_mangle]
pub unsafe extern "C" fn wf_pair_valid(
    base: *const u32, shown: *const u32, bc: u32, sc: u32, exact: bool, saved: u64,
) -> bool {
    spectrum::pair_valid(
        core::slice::from_raw_parts(base, CHANNELS),
        core::slice::from_raw_parts(shown, CHANNELS),
        bc, sc, exact, saved,
    )
}
