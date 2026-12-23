#![no_std]
#![forbid(unsafe_code)]
use wf_native_design::journal::{Io, Storage};
pub trait Archive {
    fn put(&mut self, stream: u64, generation: u32, src: &mut impl Storage) -> Result<(), Io>;
}
pub mod banks;
pub mod fat;
