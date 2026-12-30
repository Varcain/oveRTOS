// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

use ove::uart::{Config, DATA, FlowControl, Parity, StopBits};
use ove::{AsyncUart, Error, Uart, UartStorage, ffi};
use static_cell::StaticCell;
use std::future::Future;
use std::mem::MaybeUninit;
use std::ptr::null_mut;
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::task::{Context, Poll, Wake, Waker};
use std::time::Duration;

fn borrowed() {
    let mut storage = MaybeUninit::uninit();
    let mut other = MaybeUninit::uninit();
    let mut rx = [0u8; 8];
    let mut spare = [0u8; 8];
    let cfg = ffi::ove_uart_cfg {
        instance: ffi::OVE_UART_DATA,
        baudrate: 115200,
        data_bits: 8,
        parity: ffi::OVE_UART_PARITY_NONE,
        stop_bits: ffi::OVE_UART_STOP_1,
        flow_control: ffi::OVE_UART_FLOW_NONE,
        rx_buf_size: rx.len(),
    };
    let mut handle = null_mut();
    let mut contender = null_mut();
    // SAFETY: Each handle has dedicated storage through deinit. The only
    // borrowed wrapper goes out of scope before the first handle closes.
    unsafe {
        let rc = ffi::ove_uart_init(
            &mut handle,
            storage.as_mut_ptr(),
            rx.as_mut_ptr().cast(),
            &cfg,
        );
        let mut compete = || {
            ffi::ove_uart_init(
                &mut contender,
                other.as_mut_ptr(),
                spare.as_mut_ptr().cast(),
                &cfg,
            )
        };
        assert_eq!(rc, ffi::OVE_OK);
        assert_eq!(compete(), ffi::OVE_ERR_BUSY);
        {
            let uart = Uart::from_handle(handle);
            ffi::ove_uart_rx_isr_push(handle, b"rx".as_ptr().cast(), 2);
            assert_eq!(uart.write(b"tx", Duration::ZERO), Ok(2));
            uart.flush().unwrap();
            assert_eq!(uart.bytes_available(), 2);
            let mut buf = [0; 2];
            assert_eq!(uart.read(&mut buf, Duration::ZERO), Ok(2));
            assert_eq!(&buf, b"rx");
        }
        assert_eq!(compete(), ffi::OVE_ERR_BUSY);
        ffi::ove_uart_deinit(handle);
        assert_eq!(compete(), ffi::OVE_OK);
        ffi::ove_uart_deinit(contender);
    }
}

unsafe extern "C" {
    fn posix_irq_enter_isr();
    fn posix_irq_leave_isr();
}

static_assertions::assert_not_impl_any!(Uart: Send, Copy, Clone);
static_assertions::assert_not_impl_any!(AsyncUart: Send, Copy, Clone);
static_assertions::assert_impl_all!(&Uart: Send, Sync);
static_assertions::assert_impl_all!(&AsyncUart: Send, Sync);

fn config(instance: u32) -> Config {
    Config {
        instance,
        baudrate: 115200,
        data_bits: 8,
        parity: Parity::None,
        stop_bits: StopBits::One,
        flow_control: FlowControl::None,
    }
}

fn push(port: &Uart, data: &[u8]) {
    // SAFETY: the stub copies the slice during the live borrow.
    unsafe { ffi::ove_uart_rx_isr_push(port.raw(), data.as_ptr().cast(), data.len()) }
}

struct Count(AtomicUsize);
impl Wake for Count {
    fn wake(self: Arc<Self>) {
        self.0.fetch_add(1, Ordering::Relaxed);
    }
}

fn main() {
    borrowed();
    static SLOT: UartStorage<4> = UartStorage::new();
    static OTHER: UartStorage<8> = UartStorage::new();
    static LOST: UartStorage<8> = UartStorage::new();
    static FAILED: StaticCell<AsyncUart> = StaticCell::new();
    static ARMED: StaticCell<AsyncUart> = StaticCell::new();
    assert_eq!(DATA, ffi::OVE_UART_DATA);
    assert_eq!(
        SLOT.init(config(u32::MAX)).unwrap_err(),
        Error::InvalidParam
    );
    #[cfg(not(zero_heap))]
    {
        assert_eq!(Uart::new(config(DATA), 0).unwrap_err(), Error::InvalidParam);
        let port = Uart::new(config(DATA), 4).unwrap();
        assert_eq!(SLOT.init(config(DATA)).unwrap_err(), Error::Busy);
        push(&port, b"abcde");
        assert_eq!(port.bytes_available(), 4);
    }
    let port = SLOT.init(config(DATA)).unwrap();
    assert_eq!(SLOT.init(config(2)).unwrap_err(), Error::Busy);
    assert_eq!(OTHER.init(config(DATA)).unwrap_err(), Error::Busy);
    push(&port, b"abcde");
    let mut buf = [0; 4];
    // SAFETY: balanced host IRQ mask on this thread.
    let key = unsafe { ffi::ove_irq_lock() };
    assert_eq!(OTHER.init(config(2)).unwrap_err(), Error::NotSupported);
    assert_eq!(port.bytes_available(), 0);
    assert_eq!(
        port.read(&mut buf, Duration::ZERO),
        Err(Error::NotSupported)
    );
    assert_eq!(port.write(b"x", Duration::ZERO), Err(Error::NotSupported));
    assert_eq!(port.flush(), Err(Error::NotSupported));
    unsafe { ffi::ove_irq_unlock(key) };
    std::thread::scope(|s| {
        s.spawn(|| assert_eq!(port.write(b"x", Duration::ZERO), Ok(1)));
        assert_eq!(port.read(&mut buf[..2], Duration::ZERO), Ok(2));
    });
    push(&port, b"ef");
    assert_eq!(port.read(&mut buf, Duration::ZERO), Ok(4));
    assert_eq!(&buf, b"cdef");
    drop(AsyncUart::new(port));

    std::mem::forget(LOST.init(config(3)).unwrap());
    assert_eq!(LOST.init(config(4)).unwrap_err(), Error::Busy);
    assert_eq!(SLOT.init(config(3)).unwrap_err(), Error::Busy);
    let failed = FAILED.init(AsyncUart::new(OTHER.init(config(2)).unwrap()));
    let abandoned = SLOT.init(config(4)).unwrap();
    // SAFETY: balanced simulated ISR on the host test thread.
    unsafe { posix_irq_enter_isr() };
    assert!(matches!(failed.arm(), Err(Error::NotSupported)));
    drop(abandoned);
    unsafe { posix_irq_leave_isr() };
    static FINAL: UartStorage<8> = UartStorage::new();
    assert_eq!(OTHER.init(config(DATA)).unwrap_err(), Error::Busy);
    assert_eq!(SLOT.init(config(DATA)).unwrap_err(), Error::Busy);
    for instance in [2, 4] {
        assert_eq!(FINAL.init(config(instance)).unwrap_err(), Error::Busy);
    }

    let ready = ARMED
        .init(AsyncUart::new(FINAL.init(config(DATA)).unwrap()))
        .arm()
        .unwrap();
    let count = Arc::new(Count(AtomicUsize::new(0)));
    let waker = Waker::from(count.clone());
    let mut cx = Context::from_waker(&waker);
    {
        let mut read = std::pin::pin!(ready.read(&mut buf));
        assert!(read.as_mut().poll(&mut cx).is_pending());
        assert_eq!(count.0.load(Ordering::Relaxed), 0);
        push(ready.inner(), b"wake");
        assert_eq!(count.0.load(Ordering::Relaxed), 1);
        assert_eq!(read.as_mut().poll(&mut cx), Poll::Ready(Ok(4)));
    }
    assert_eq!(&buf, b"wake");
}
