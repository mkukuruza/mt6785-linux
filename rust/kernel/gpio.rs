// SPDX-License-Identifier: GPL-2.0

//! Minimal GPIO consumer descriptor abstractions (`linux/gpio/consumer.h`).

use crate::{
    bindings,
    device::{Bound, Device},
    error::from_err_ptr,
    prelude::*,
};

/// A device-managed optional GPIO output descriptor (`struct gpio_desc *`).
///
/// The descriptor is released automatically by devres when the owning device
/// unbinds. A `None` inner pointer represents an absent optional GPIO.
pub struct OptionalDesc {
    raw: *mut bindings::gpio_desc,
}

// SAFETY: `struct gpio_desc` may be driven from any thread in sleepable context
// while the owning device remains bound.
unsafe impl Send for OptionalDesc {}
// SAFETY: `gpiod_set_value_cansleep` is safe to invoke on a valid descriptor.
unsafe impl Sync for OptionalDesc {}

impl OptionalDesc {
    /// Request an optional output GPIO initialised logically low (`GPIOD_OUT_LOW`).
    pub fn devm_get_out_low(dev: &Device<Bound>, con_id: &CStr) -> Result<Self> {
        // SAFETY: `dev.as_raw()` is a valid bound `struct device *` and
        // `con_id.as_char_ptr()` is a NUL-terminated C string.
        let raw = unsafe {
            bindings::devm_gpiod_get_optional(
                dev.as_raw(),
                con_id.as_char_ptr(),
                bindings::gpiod_flags_GPIOD_OUT_LOW,
            )
        };
        let raw = from_err_ptr(raw)?;
        Ok(Self { raw })
    }

    /// Drive the GPIO to logical `value` (no-op if the optional GPIO is absent).
    pub fn set_value_cansleep(&self, value: bool) {
        if !self.raw.is_null() {
            // SAFETY: `self.raw` is a valid non-null `struct gpio_desc *`.
            unsafe { bindings::gpiod_set_value_cansleep(self.raw, i32::from(value)) };
        }
    }
}
