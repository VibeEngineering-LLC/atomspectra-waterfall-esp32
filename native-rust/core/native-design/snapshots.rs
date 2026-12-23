// Single owner. No borrow survives the synchronous read closure.
pub struct Pool<const N: usize> {
    slots: [[u64; N]; 2],
    front: Option<(usize, u64)>,
}
#[derive(Debug, Eq, PartialEq)]
pub enum Failure {
    Incomplete,
    Old,
    Empty,
    Stale,
}
impl<const N: usize> Pool<N> {
    pub const fn new() -> Self {
        Self {
            slots: [[0; N]; 2],
            front: None,
        }
    }
    // The source is the complete array owned by the accumulator.
    pub fn publish(&mut self, generation: u64, src: &[u64; N]) -> Result<(), Failure> {
        self.stage(generation, src.iter().copied())
    }
    fn stage(
        &mut self,
        generation: u64,
        mut values: impl Iterator<Item = u64>,
    ) -> Result<(), Failure> {
        let next = match self.front {
            Some((_, g)) if generation <= g => return Err(Failure::Old),
            Some((active, _)) => 1 - active,
            None => 0,
        };
        for x in &mut self.slots[next] {
            *x = values.next().ok_or(Failure::Incomplete)?;
        }
        if values.next().is_some() {
            return Err(Failure::Incomplete);
        }
        self.front = Some((next, generation));
        Ok(())
    }
    pub fn read<R>(
        &self,
        expected: Option<u64>,
        copy: impl FnOnce(u64, &[u64; N]) -> R,
    ) -> Result<R, Failure> {
        let (idx, g) = self.front.ok_or(Failure::Empty)?;
        if expected.is_some_and(|v| v != g) {
            return Err(Failure::Stale);
        }
        Ok(copy(g, &self.slots[idx]))
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn cancelled_fill_cannot_leak_into_retry() {
        let mut p = Pool::<2>::new();
        assert_eq!(p.stage(1, [99].into_iter()), Err(Failure::Incomplete));
        assert_eq!(p.read(None, |_, _| ()), Err(Failure::Empty));
        p.publish(1, &[1, 2]).unwrap();
        for input in [&[42][..], &[3, 4, 5][..]] {
            assert_eq!(p.stage(2, input.iter().copied()), Err(Failure::Incomplete));
            assert_eq!(p.read(Some(1), |_, v| *v), Ok([1, 2]));
        }
        p.publish(2, &[7, 8]).unwrap();
        assert_eq!(p.read(Some(2), |_, v| *v), Ok([7, 8]));
    }
    #[test]
    fn slow_reader_owns_bytes_and_cannot_mix_versions() {
        let mut p = Pool::<2>::new();
        p.publish(1, &[1, 2]).unwrap();
        let (g, owned) = p.read(None, |g, x| (g, *x)).unwrap();
        p.publish(2, &[3, 4]).unwrap();
        p.publish(3, &[5, 6]).unwrap();
        assert_eq!(owned, [1, 2]);
        assert_eq!(p.read(Some(g), |_, _| ()), Err(Failure::Stale));
        assert_eq!(p.publish(3, &[0, 0]), Err(Failure::Old));
        assert_eq!(p.read(Some(3), |_, v| *v), Ok([5, 6]));
    }
}
