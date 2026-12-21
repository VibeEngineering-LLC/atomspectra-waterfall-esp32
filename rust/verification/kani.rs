// Intended as crate module under #[cfg(kani)]. Not executed on Windows.
#[kani::proof]
fn restore_priority() {
 let m: bool=kani::any(); let t: bool=kani::any(); let b: bool=kani::any();
 let r=crate::wf_restore_pick(m,t,b);
 assert!(r<=3); assert!(!m || r==1); assert!(m || !t || r==2);
 assert!(m || t || !b || r==3); assert!(m || t || b || r==0);
}
#[kani::proof]
fn sanitize_domain() {
 let n:i32=kani::any(); let v:bool=kani::any();
 let o=crate::wf_restore_calibration_order(n);
 assert_eq!(o, if (0..5).contains(&n) {n} else {0});
 assert_eq!(crate::wf_restore_calibration_valid(n,v), v && n>=0 && n<5);
}
