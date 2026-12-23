//! One producer, one writer, a separate return queue. No blocking operations
//! on the receiving side and no allocation in the hot path.
use crate::{journal::Storage, Error, Key, Recorder, Stamp};
use heapless::spsc::{Consumer, Producer, Queue};
pub struct Frame<'b, const N: usize> {
    pub stamp: Stamp,
    pub bins: &'b mut [u32; N],
}
pub struct Receipt<'b, const N: usize> {
    pub frame: Frame<'b, N>,
    pub result: Result<Key, Error>,
}
pub struct Link<'b, const N: usize, const Q: usize> {
    pending: Queue<Frame<'b, N>, Q>,
    done: Queue<Receipt<'b, N>, Q>,
}
pub struct Receiver<'q, 'b, const N: usize> {
    tx: Producer<'q, Frame<'b, N>>,
    rx: Consumer<'q, Receipt<'b, N>>,
}
pub struct Worker<'q, 'b, const N: usize> {
    rx: Consumer<'q, Frame<'b, N>>,
    tx: Producer<'q, Receipt<'b, N>>,
    pending: Option<Receipt<'b, N>>,
}
#[derive(Debug, PartialEq, Eq)]
pub enum Progress {
    Idle,
    Returned,
    Backpressure,
}
impl<'b, const N: usize, const Q: usize> Link<'b, N, Q> {
    pub const fn new() -> Self {
        Self {
            pending: Queue::new(),
            done: Queue::new(),
        }
    }
    pub fn split(&mut self) -> (Receiver<'_, 'b, N>, Worker<'_, 'b, N>) {
        let (tx, rx) = self.pending.split();
        let (ack, done) = self.done.split();
        (
            Receiver { tx, rx: done },
            Worker {
                rx,
                tx: ack,
                pending: None,
            },
        )
    }
}
impl<'b, const N: usize> Receiver<'_, 'b, N> {
    /// Diagnostic check before a new producer starts. A writer already
    /// processing a frame must also have been stopped by the caller.
    pub fn queues_empty(&self) -> bool {
        self.tx.is_empty() && self.rx.is_empty()
    }
    pub fn try_submit(&mut self, frame: Frame<'b, N>) -> Result<(), Frame<'b, N>> {
        self.tx.enqueue(frame)
    }
    pub fn try_collect(&mut self) -> Option<Receipt<'b, N>> {
        self.rx.dequeue()
    }
}
impl<const N: usize> Worker<'_, '_, N> {
    pub fn poll_one<S: Storage>(&mut self, rec: &mut Recorder<'_, S, N>) -> Progress {
        if !self.tx.ready() {
            return Progress::Backpressure;
        }
        let receipt = if let Some(v) = self.pending.take() {
            v
        } else {
            let Some(frame) = self.rx.dequeue() else {
                return Progress::Idle;
            };
            let result = rec.commit_buffer(frame.stamp, frame.bins);
            Receipt { frame, result }
        };
        match self.tx.enqueue(receipt) {
            Ok(()) => Progress::Returned,
            Err(r) => {
                self.pending = Some(r);
                Progress::Backpressure
            }
        }
    }
}
