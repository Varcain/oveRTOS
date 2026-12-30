// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

use ove::{Uart, ffi};
use std::mem::MaybeUninit;
use std::ptr::null_mut;
use std::time::Duration;

fn main() {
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
