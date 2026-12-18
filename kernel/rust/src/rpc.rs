// SPDX-License-Identifier: GPL-2.0
//! Guest GSP-RM RPC envelope and control-header bounds validation.
//!
//! Guest drivers across R570–R620 emit either 24-byte (legacy) or 40-byte
//! (extended) `GSP_RM_CONTROL` headers inside shared guest-RAM message queues.
//! Validating message lengths and parameter sizes with checked arithmetic
//! eliminates integer underflow, truncation, and out-of-bounds kernel reads.

use crate::EINVAL;

/// Legacy 24-byte `GSP_RM_CONTROL` header size (R570–R580).
pub const CTRL_HDR_V1_LEN: u32 = 24;
/// Extended 40-byte `GSP_RM_CONTROL` header size (R590–R620+).
pub const CTRL_HDR_V2_LEN: u32 = 40;
/// Maximum permitted single control payload size (1 MiB hard safety cap).
pub const CTRL_MAX_PAYLOAD_LEN: u32 = 1024 * 1024;

/// Decoded and validated guest control-RPC layout.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ValidatedCtrlLayout {
    /// Verified control header length (`24` or `40` bytes).
    pub hdr_len: u32,
    /// Verified payload length (`<= max_payload` and within `msg_len`).
    pub payload_len: u32,
}

/// Validate a guest `GSP_RM_CONTROL` envelope against `msg_len` and `max_payload`.
pub fn validate_ctrl_envelope(
    msg_len: u32,
    hdr_len: u32,
    params_size: u32,
    max_payload: u32,
) -> Result<ValidatedCtrlLayout, i32> {
    if hdr_len != CTRL_HDR_V1_LEN && hdr_len != CTRL_HDR_V2_LEN {
        return Err(EINVAL);
    }
    let cap = if max_payload == 0 || max_payload > CTRL_MAX_PAYLOAD_LEN {
        CTRL_MAX_PAYLOAD_LEN
    } else {
        max_payload
    };
    let avail = msg_len.checked_sub(hdr_len).ok_or(EINVAL)?;
    if params_size > avail || params_size > cap {
        return Err(EINVAL);
    }
    let total = hdr_len.checked_add(params_size).ok_or(EINVAL)?;
    if total > msg_len {
        return Err(EINVAL);
    }
    Ok(ValidatedCtrlLayout {
        hdr_len,
        payload_len: params_size,
    })
}

/// C FFI entry point for [`validate_ctrl_envelope`].
///
/// # Safety
/// `out_payload_len`, if non-null, must point to a valid writable `u32`.
#[no_mangle]
pub unsafe extern "C" fn vgsp_rs_rpc_validate_ctrl(
    msg_len: u32,
    hdr_len: u32,
    params_size: u32,
    max_payload: u32,
    out_payload_len: *mut u32,
) -> i32 {
    match validate_ctrl_envelope(msg_len, hdr_len, params_size, max_payload) {
        Ok(layout) => {
            if !out_payload_len.is_null() {
                // SAFETY: caller guarantees valid writable pointer when non-null.
                unsafe { *out_payload_len = layout.payload_len };
            }
            0
        }
        Err(e) => e,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn accepts_v1_and_v2_ctrl_headers() {
        let v1 = validate_ctrl_envelope(64, 24, 32, 4096).unwrap();
        assert_eq!(v1.hdr_len, 24);
        assert_eq!(v1.payload_len, 32);

        let v2 = validate_ctrl_envelope(128, 40, 88, 4096).unwrap();
        assert_eq!(v2.hdr_len, 40);
        assert_eq!(v2.payload_len, 88);
    }

    #[test]
    fn rejects_invalid_header_underflow_and_oversized_payload() {
        assert_eq!(validate_ctrl_envelope(64, 16, 16, 4096), Err(EINVAL));
        assert_eq!(validate_ctrl_envelope(20, 24, 0, 4096), Err(EINVAL));
        assert_eq!(validate_ctrl_envelope(64, 24, 41, 4096), Err(EINVAL));
        assert_eq!(validate_ctrl_envelope(8192, 40, 5000, 4096), Err(EINVAL));
        assert_eq!(
            validate_ctrl_envelope(u32::MAX, 40, CTRL_MAX_PAYLOAD_LEN + 1, 0),
            Err(EINVAL)
        );
    }
}
