// Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
use super::{SERIAL, screen, text_test_send, value};
use ove::Error;
use ove::lvgl::{
    self, Animation, BufferedLabel, EventTarget, Label, Msgbox, Obj, TextStorage, Widget,
};
use std::fmt;
use std::sync::atomic::{AtomicBool, Ordering};

unsafe extern "C" {
    fn canvas_test_pool_allocator() -> i32;
}

#[test]
fn deleted_alias_and_pending_animation() {
    static TICK: AtomicBool = AtomicBool::new(false);
    let _serial = SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    let root = screen();
    let _lock = lvgl::lock();
    let stale = Label::create(root);
    let ptr = stale.raw();
    let pending = Animation::new().tick_fn(stale, |_, _| TICK.store(true, Ordering::Relaxed));
    unsafe { stale.del() };
    let replacement = Label::create(root);
    if unsafe { canvas_test_pool_allocator() } != 0 {
        assert_eq!(ptr, replacement.raw(), "exercise same-address reuse");
    }
    assert!(stale.raw().is_null());
    replacement.set_text("live").unwrap();
    assert_eq!(stale.set_text("wrong"), Err(Error::BadHandle));
    assert!(std::panic::catch_unwind(|| stale.get_width()).is_err());
    assert_eq!(value(replacement), "live");
    let data = std::ptr::dangling_mut();
    replacement.set_user_data(data);
    Animation::new()
        .tick_fn(replacement, |obj, _| {
            TICK.store(obj.is_valid(), Ordering::Relaxed)
        })
        .start();
    assert!(TICK.swap(false, Ordering::Relaxed));
    assert_eq!(replacement.get_user_data(), data);
    pending.start();
    assert!(!TICK.load(Ordering::Relaxed));
    lvgl::stop_animations(replacement);
}

#[test]
fn deleted_label_cannot_attach_occupied_storage() -> ove::Result<()> {
    static STORAGE: TextStorage<16> = TextStorage::new();
    let _serial = SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    let root = screen();
    let _lock = lvgl::lock();
    let stale = Label::create(root);
    stale.text_buffered(&STORAGE, format_args!("old"))?;
    unsafe { stale.del() };
    let live = Label::create(root);
    let current = live.text_buffered(&STORAGE, format_args!("live"))?;
    assert!(matches!(
        live.text_buffered(&STORAGE, format_args!("wrong")),
        Err(Error::Busy)
    ));
    assert!(matches!(
        stale.text_buffered(&STORAGE, format_args!("wrong")),
        Err(Error::BadHandle)
    ));
    assert_eq!(value(live), "live");
    current.set_text("updated")?;
    assert_eq!(value(live), "updated");
    Ok(())
}

#[test]
fn nested_updates_reject_stale_buffered_labels() -> ove::Result<()> {
    static STORAGE: TextStorage<16> = TextStorage::new();
    struct Nested {
        deleted: BufferedLabel<16>,
        previous: BufferedLabel<16>,
        current: BufferedLabel<16>,
    }
    impl fmt::Display for Nested {
        fn fmt(&self, out: &mut fmt::Formatter<'_>) -> fmt::Result {
            assert_eq!(self.current.set_text("nested"), Err(Error::Busy));
            assert_eq!(self.deleted.set_text("nested"), Err(Error::BadHandle));
            assert_eq!(self.previous.set_text("nested"), Err(Error::BadHandle));
            assert_eq!(value(self.current.label()), "live");
            out.write_str("outer")
        }
    }

    let _serial = SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    let root = screen();
    let _lock = lvgl::lock();
    let stale = Label::create(root);
    let deleted = stale.text_buffered(&STORAGE, format_args!("old"))?;
    unsafe { stale.del() };
    let live = Label::create(root);
    let previous = live.text_buffered(&STORAGE, format_args!("first"))?;
    live.set_text("replacement")?;
    let current = live.text_buffered(&STORAGE, format_args!("live"))?;
    let nested = Nested {
        deleted,
        previous,
        current,
    };
    current.set_text_fmt(format_args!("{nested}"))?;
    assert_eq!(value(live), "outer");
    Ok(())
}

#[test]
fn recursive_cleanup_and_delete_event() {
    static INVALID: AtomicBool = AtomicBool::new(false);
    let _serial = SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    let root = screen();
    let _lock = lvgl::lock();
    let parent = Obj::create(root);
    let child = Obj::create(parent);
    let grandchild = Label::create(child).on_fn(ove::ffi::LV_EVENT_DELETE, |event| {
        INVALID.store(event.target().raw().is_null(), Ordering::Relaxed);
    });
    let alias = child.get_child(0);
    unsafe { parent.clean() };
    assert!(INVALID.load(Ordering::Relaxed));
    assert!(child.raw().is_null() && alias.as_raw().is_null());
    assert_eq!(grandchild.set_text("gone"), Err(Error::BadHandle));
    assert!(parent.get_child(0).raw().is_null());
    assert!(root.parent().raw().is_null());
    let nested = Label::create(parent);
    unsafe { parent.del() };
    assert!(nested.raw().is_null());
}

#[test]
fn native_close_click_invalidates_views() {
    let _serial = SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    let root = screen();
    let _lock = lvgl::lock();
    let dialog = Msgbox::create(root).add_close_button();
    let button = dialog.get_header().get_child(-1);
    let content = dialog.get_content();
    unsafe { text_test_send(button.raw().cast()) };
    assert!(dialog.raw().is_null() && content.raw().is_null() && button.raw().is_null());
    assert!(matches!(dialog.add_text("gone"), Err(Error::BadHandle)));
}
