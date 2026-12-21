#[path="../src/spectrum.rs"]
mod spectrum;
use spectrum::*;

#[test]
fn fold_and_replay() {
    for k in 0..8192 {
        let mut b = [0u32;8192];
        let mut s = [0u32;8192];
        let mut d = [0u32;8192];
        s[k]=10;
        d[8191-k]=11;
        assert!(publish(&mut b,&mut s,&d,false));
        assert_eq!(total(&s),21);
        assert_eq!(legacy(&b,&s),11);
        let old = s;
        assert!(!publish(&mut b,&mut s,&d,false));
        assert_eq!(s,old);
    }
}

#[test]
fn restored_replay() {
    let saved = [u32::MAX-5;8192];
    let dev = [u32::MAX;8192];
    let mut s = dev;
    let mut b = [0;8192];
    assert!(restore(&mut b,&s,&saved,0,0,u32::MAX,u32::MAX,true));
    assert_eq!(legacy(&b,&s),0);
    let exact=total(&dev);
    assert_eq!(prior(&b,&s,true,exact),35184372080640);
    assert!(!publish(&mut b,&mut s,&dev,false));
    assert_eq!(b,saved);
    assert_eq!(s,dev);
    assert!(publish(&mut b,&mut s,&dev,true));
    assert_eq!(b,dev);
    assert_eq!(s,dev);
    assert_eq!(counter(2,u32::MAX-5,exact,true),u32::MAX);
    assert_eq!(time(1,u32::MAX,true,false,0,1),u32::MAX);
}

#[test]
fn invalid_and_failure() {
    let mut b=[0;8192];
    let mut saved=[1;8192];
    saved[8191]=2;
    assert!(!restore(&mut b,&[1;8192],&saved,0,0,0,0,false));
    assert_eq!(b,[0;8192]);
    assert_eq!(read_action(false,true,false),2);
    assert_eq!(read_action(false,true,true),3);
    assert!(!epoch(0,1));
    assert!(defer(11,10,false));
    assert!(forced(0,1,0,0,0,false));
    assert!(!forced(11,10,0,10,11,true));
}

#[test]
fn pair_consistency() {
    let mut b=[0u32;8192];
    let mut s=[0u32;8192];
    s[0]=10;
    assert!(!pair_valid(&b,&s,0,11,true,10));
    assert!(!pair_valid(&b,&s,0,11,false,0));
    assert!(pair_valid(&b,&s,0,10,true,10));
    b[1]=1;
    assert!(!pair_valid(&b,&s,1,10,true,9));
    let m=u32::MAX;
    b[1]=m-10;
    s[1]=m;
    assert!(pair_valid(&b,&s,m-10,m,true,20));
    assert!(!pair_valid(&b,&s,m-10,m,true,19));
    assert!(pair_valid(&b,&s,m-10,m,true,m as u64+10));
    assert!(!pair_valid(&b,&s,m-10,m,true,m as u64+11));
    assert!(pair_valid(&b,&s,m-10,m,false,0));
    assert!(!pair_valid(&b,&s,m-11,m,false,0));
}
