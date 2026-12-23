#![no_std]
#![forbid(unsafe_code)]
use embassy_futures::select::{Either, select};
use embassy_sync::{blocking_mutex::raw::CriticalSectionRawMutex, signal::Signal};

/// Poll the same transfer first on every wake. A ready error must reach
/// Acquisition::packet before it can promote the deferred sweep.
/// A successful packet also drains the queue, so USB cannot starve receipts.
pub async fn receive<T>(
    transfer: impl core::future::Future<Output = T>,
    done: &Signal<CriticalSectionRawMutex, ()>,
    mut drain: impl FnMut(),
) -> T {
    let mut transfer = core::pin::pin!(transfer);
    loop {
        match select(transfer.as_mut(), done.wait()).await {
            Either::First(out) => return out,
            Either::Second(()) => drain(),
        }
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    use core::{
        cell::Cell,
        future::{Future, poll_fn, ready},
        task::{Context, Poll, Waker},
    };
    #[test]
    fn disconnect_precedes_ack() {
        let signal = Signal::new();
        signal.signal(());
        let mut op = core::pin::pin!(receive(ready(Err::<(), _>(1)), &signal, || panic!()));
        assert_eq!(
            op.as_mut().poll(&mut Context::from_waker(Waker::noop())),
            Poll::Ready(Err(1))
        );
        assert!(signal.signaled());
    }
    #[test]
    fn pending_transfer_survives_ack() {
        let signal = Signal::new();
        let count = Cell::new(0);
        let transfer = poll_fn(|_| {
            if count.get() == 1 {
                Poll::Ready(8)
            } else {
                Poll::Pending
            }
        });
        let mut op = core::pin::pin!(receive(transfer, &signal, || count.set(count.get() + 1)));
        let mut cx = Context::from_waker(Waker::noop());
        assert!(op.as_mut().poll(&mut cx).is_pending());
        signal.signal(());
        assert_eq!(op.as_mut().poll(&mut cx), Poll::Ready(8));
        assert_eq!(count.get(), 1);
    }
}
