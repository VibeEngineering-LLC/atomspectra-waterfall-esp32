// Abstract selection after physical readback and format checks, not a flash driver.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Generation {
    pub id: u64,
    pub epoch: u64,
    pub through: u64,
    pub digest: [u8; 32],
}
#[derive(Clone, Copy, Debug)]
pub enum Scan {
    Erased,
    Torn,
    Unreadable,
    Unsupported,
    Marked {
        head: Generation,
        baseline: Generation,
        rows: Generation,
        marker: Generation,
    },
}
#[derive(Debug, PartialEq, Eq)]
pub enum Halt {
    Io,
    Conflict,
    NoSnapshot,
    Format,
    Corrupt,
}
fn candidate(s: Scan) -> Result<Option<Generation>, Halt> {
    match s {
        Scan::Erased | Scan::Torn => Ok(None),
        Scan::Unreadable => Err(Halt::Io),
        Scan::Unsupported => Err(Halt::Format),
        Scan::Marked {
            head,
            baseline,
            rows,
            marker,
        } if head == baseline && head == rows && head == marker => Ok(Some(head)),
        Scan::Marked { .. } => Err(Halt::Corrupt),
    }
}
pub fn recover(a: Scan, b: Scan) -> Result<Generation, Halt> {
    match (candidate(a)?, candidate(b)?) {
        (None, None) => Err(Halt::NoSnapshot),
        (Some(x), None) | (None, Some(x)) => Ok(x),
        (Some(a), Some(b)) => {
            let (old, new) = if a.id <= b.id { (a, b) } else { (b, a) };
            if (old.id == new.id && old != new)
                || old.epoch > new.epoch
                || old.through > new.through
            {
                return Err(Halt::Conflict);
            }
            Ok(new)
        }
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    const A: Generation = Generation {
        id: 1,
        epoch: 0,
        through: 100,
        digest: [1; 32],
    };
    const B: Generation = Generation {
        id: 2,
        epoch: 0,
        through: 101,
        digest: [2; 32],
    };
    fn good(g: Generation) -> Scan {
        Scan::Marked {
            head: g,
            baseline: g,
            rows: g,
            marker: g,
        }
    }
    #[test]
    fn valid_marker_required() {
        for pending in [Scan::Erased, Scan::Torn] {
            assert_eq!(recover(good(A), pending), Ok(A));
        }
        assert_eq!(recover(good(B), good(A)), Ok(B));
        assert_eq!(recover(good(B), good(B)), Ok(B));
        assert_eq!(
            recover(
                good(A),
                Scan::Marked {
                    head: B,
                    baseline: A,
                    rows: B,
                    marker: B
                }
            ),
            Err(Halt::Corrupt)
        );
    }
    #[test]
    fn fail_closed() {
        for (other, err) in [
            (Scan::Unreadable, Halt::Io),
            (Scan::Unsupported, Halt::Format),
            (good(Generation { id: 1, ..B }), Halt::Conflict),
            (good(Generation { through: 99, ..B }), Halt::Conflict),
        ] {
            assert_eq!(recover(good(A), other), Err(err));
        }
        assert_eq!(recover(Scan::Erased, Scan::Torn), Err(Halt::NoSnapshot));
    }

    #[test]
    fn every_component_and_epoch_in_both_orders() {
        for bad in [
            Scan::Marked {
                head: B,
                baseline: B,
                rows: A,
                marker: B,
            },
            Scan::Marked {
                head: B,
                baseline: B,
                rows: B,
                marker: A,
            },
            Scan::Marked {
                head: B,
                baseline: A,
                rows: B,
                marker: B,
            },
        ] {
            for (x, y) in [(bad, good(A)), (good(A), bad)] {
                assert_eq!(recover(x, y), Err(Halt::Corrupt));
            }
        }
        let old = good(Generation { epoch: 1, ..A });
        for (x, y) in [(old, good(B)), (good(B), old)] {
            assert_eq!(recover(x, y), Err(Halt::Conflict));
        }
    }
}
