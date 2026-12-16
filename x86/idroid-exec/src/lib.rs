// SPDX-License-Identifier: GPL-3.0-or-later

//! C ABI shim around Stela's translator and block runtime.
//!
//! Every exported function catches panics and returns an error code; no panic
//! or Rust unwind crosses the FFI boundary. The caller owns all pointers
//! returned by `create` functions and releases them with the matching `_destroy`.

use std::cell::RefCell;
use std::ffi::{CStr, CString, c_char};
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::path::PathBuf;
use std::ptr;
use std::slice;

use stela_compiler::GuestAddress;
use stela_compiler::GuestState;
use stela_compiler::block::{SynchronousTrap, TrapKind};
use stela_engine::blocks::{BlockRuntime, StopReason, ThreadState};
use stela_engine::memory::{MemoryRegionSpec, OwnedMemory};

pub const IDROID_EXEC_OK: i32 = 0;
pub const IDROID_EXEC_ERR_INVALID: i32 = -1;
pub const IDROID_EXEC_ERR_ENGINE: i32 = -2;
pub const IDROID_EXEC_ERR_PANIC: i32 = -3;

pub const IDROID_EXEC_STOP_ADDRESS: u32 = 0;
pub const IDROID_EXEC_STOP_SVC: u32 = 1;
pub const IDROID_EXEC_STOP_BRK: u32 = 2;
pub const IDROID_EXEC_STOP_BUDGET: u32 = 3;
pub const IDROID_EXEC_STOP_UNSUPPORTED: u32 = 4;
pub const IDROID_EXEC_STOP_OTHER: u32 = 5;

pub const IDROID_EXEC_TRAP_NONE: u32 = 0;
pub const IDROID_EXEC_TRAP_SVC: u32 = 1;
pub const IDROID_EXEC_TRAP_BRK: u32 = 2;

pub const IDROID_EXEC_MEM_READ: u32 = 1;
pub const IDROID_EXEC_MEM_WRITE: u32 = 2;
pub const IDROID_EXEC_MEM_EXEC: u32 = 4;

thread_local! {
    static LAST_ERROR: RefCell<CString> = RefCell::new(CString::new("").expect("empty CString"));
}

fn set_last_error(message: &str) {
    let clean: String = message.chars().map(|c| if c == '\0' { ' ' } else { c }).collect();
    let value = CString::new(clean).unwrap_or_else(|_| CString::new("error").expect("literal CString"));
    let _ = LAST_ERROR.try_with(|cell| {
        if let Ok(mut slot) = cell.try_borrow_mut() {
            *slot = value;
        }
    });
}

fn engine_error(error: impl std::fmt::Display) -> i32 {
    set_last_error(&error.to_string());
    IDROID_EXEC_ERR_ENGINE
}

fn invalid(message: &str) -> i32 {
    set_last_error(message);
    IDROID_EXEC_ERR_INVALID
}

fn panic_code(payload: Box<dyn std::any::Any + Send>) -> i32 {
    let detail = if let Some(text) = payload.downcast_ref::<&str>() {
        (*text).to_owned()
    } else if let Some(text) = payload.downcast_ref::<String>() {
        text.clone()
    } else {
        "unknown panic payload".to_owned()
    };
    set_last_error(&format!("panic: {detail}"));
    IDROID_EXEC_ERR_PANIC
}

fn ffi<F: FnOnce() -> i32>(body: F) -> i32 {
    match catch_unwind(AssertUnwindSafe(body)) {
        Ok(code) => code,
        Err(payload) => panic_code(payload),
    }
}

/// Opaque runtime: owns the translated block runtime, the mapped guest memory
/// and the private on-disk translation cache directory.
pub struct IdroidExecRuntime {
    runtime: BlockRuntime,
    memory: Vec<OwnedMemory>,
    cache_dir: PathBuf,
    cache_owned: bool,
}

/// Opaque guest thread state.
pub struct IdroidExecThread {
    state: ThreadState,
}

/// Stop report filled by `idroid_exec_run`.
#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct IdroidExecStop {
    pub reason: u32,
    pub trap_kind: u32,
    pub svc_immediate: u32,
    pub reserved: u32,
    pub trapping_pc: u64,
    pub exception_return_pc: u64,
    pub blocks_executed: u64,
}

static NEXT_CACHE_ID: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);

fn fill_stop(stop: &mut IdroidExecStop, reason: u32, state_pc: u64, blocks: usize) {
    *stop = IdroidExecStop {
        reason,
        blocks_executed: blocks as u64,
        trapping_pc: state_pc,
        ..IdroidExecStop::default()
    };
}

fn fill_trap_stop(stop: &mut IdroidExecStop, trap: &SynchronousTrap, blocks: usize) -> u32 {
    let (reason, kind) = match trap.kind {
        TrapKind::SupervisorCall => (IDROID_EXEC_STOP_SVC, IDROID_EXEC_TRAP_SVC),
        TrapKind::SoftwareBreakpoint => (IDROID_EXEC_STOP_BRK, IDROID_EXEC_TRAP_BRK),
    };
    *stop = IdroidExecStop {
        reason,
        trap_kind: kind,
        svc_immediate: u32::from(trap.immediate),
        reserved: 0,
        trapping_pc: trap.instruction_pc.0,
        exception_return_pc: trap.exception_return_pc.0,
        blocks_executed: blocks as u64,
    };
    reason
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_runtime_create(
    cache_dir: *const c_char,
    out_runtime: *mut *mut IdroidExecRuntime,
) -> i32 {
    ffi(|| {
        if out_runtime.is_null() {
            return invalid("out_runtime is null");
        }
        // SAFETY: out_runtime was checked non-null and points to caller storage.
        unsafe { *out_runtime = ptr::null_mut() };

        let explicit = if cache_dir.is_null() {
            None
        } else {
            // SAFETY: caller passes a NUL-terminated string for the duration of the call.
            let text = match unsafe { CStr::from_ptr(cache_dir) }.to_str() {
                Ok(text) => text,
                Err(_) => return invalid("cache_dir is not valid UTF-8"),
            };
            if text.is_empty() {
                None
            } else {
                Some(PathBuf::from(text))
            }
        };

        let (path, owned) = match explicit {
            Some(path) => (path, false),
            None => {
                let id = NEXT_CACHE_ID.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                (
                    PathBuf::from(format!(
                        ".idroid-exec-cache-{}-{}",
                        std::process::id(),
                        id
                    )),
                    true,
                )
            }
        };
        if let Err(error) = std::fs::create_dir_all(&path) {
            return engine_error(format_args!("create cache directory {:?}: {error}", path));
        }

        let runtime = BlockRuntime::new(1, path.clone());
        let handle = Box::new(IdroidExecRuntime {
            runtime,
            memory: Vec::new(),
            cache_dir: path,
            cache_owned: owned,
        });
        // SAFETY: handle is a fresh heap allocation whose ownership moves to the caller.
        unsafe { *out_runtime = Box::into_raw(handle) };
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_runtime_destroy(runtime: *mut IdroidExecRuntime) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if runtime.is_null() {
            return;
        }
        // SAFETY: runtime came from Box::into_raw in idroid_exec_runtime_create and
        // is destroyed exactly once by its owner.
        let handle = unsafe { Box::from_raw(runtime) };
        if handle.cache_owned {
            let _ = std::fs::remove_dir_all(&handle.cache_dir);
        }
    }));
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_register_code(
    runtime: *mut IdroidExecRuntime,
    base: u64,
    code: *const u8,
    len: usize,
) -> i32 {
    ffi(|| {
        if runtime.is_null() {
            return invalid("runtime is null");
        }
        if code.is_null() {
            return invalid("code is null");
        }
        if len == 0 {
            return invalid("code length is zero");
        }
        // SAFETY: runtime is live and exclusively borrowed for this call; the caller
        // supplies len readable bytes at code.
        let rt = unsafe { &mut *runtime };
        // SAFETY: code is non-null and len bytes are readable for the call.
        let bytes = unsafe { slice::from_raw_parts(code, len) }.to_vec();
        match rt.runtime.register_code(GuestAddress(base), bytes) {
            Ok(_) => IDROID_EXEC_OK,
            Err(error) => engine_error(error),
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_map_memory(
    runtime: *mut IdroidExecRuntime,
    guest_address: u64,
    size: u64,
    initial_bytes: *const u8,
    initial_bytes_len: usize,
    rwx_flags: u32,
) -> i32 {
    ffi(|| {
        if runtime.is_null() {
            return invalid("runtime is null");
        }
        if rwx_flags & !(IDROID_EXEC_MEM_READ | IDROID_EXEC_MEM_WRITE | IDROID_EXEC_MEM_EXEC) != 0 {
            return invalid("rwx_flags has unknown bits");
        }
        if initial_bytes_len > 0 && initial_bytes.is_null() {
            return invalid("initial_bytes is null with nonzero length");
        }
        if initial_bytes_len as u64 > size {
            return invalid("initial_bytes_len exceeds mapped size");
        }
        let initial = if initial_bytes_len == 0 {
            Vec::new()
        } else {
            // SAFETY: initial_bytes is non-null and initial_bytes_len bytes are readable.
            unsafe { slice::from_raw_parts(initial_bytes, initial_bytes_len) }.to_vec()
        };
        let spec = MemoryRegionSpec {
            guest_address,
            virtual_bytes: size,
            initial_bytes: initial,
            readable: rwx_flags & IDROID_EXEC_MEM_READ != 0,
            writable: rwx_flags & IDROID_EXEC_MEM_WRITE != 0,
            executable: rwx_flags & IDROID_EXEC_MEM_EXEC != 0,
        };
        let mapped = match OwnedMemory::map(vec![spec]) {
            Ok(mapped) => mapped,
            Err(error) => return engine_error(error),
        };
        // SAFETY: runtime is live and exclusively borrowed for this call.
        let rt = unsafe { &mut *runtime };
        rt.memory.push(mapped);
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_thread_create(
    out_thread: *mut *mut IdroidExecThread,
) -> i32 {
    ffi(|| {
        if out_thread.is_null() {
            return invalid("out_thread is null");
        }
        // SAFETY: out_thread was checked non-null and points to caller storage.
        unsafe { *out_thread = ptr::null_mut() };
        let handle = Box::new(IdroidExecThread {
            state: ThreadState {
                registers: GuestState::default(),
                pc: GuestAddress(0),
            },
        });
        // SAFETY: handle is a fresh heap allocation whose ownership moves to the caller.
        unsafe { *out_thread = Box::into_raw(handle) };
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_thread_destroy(thread: *mut IdroidExecThread) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if thread.is_null() {
            return;
        }
        // SAFETY: thread came from Box::into_raw in idroid_exec_thread_create and
        // is destroyed exactly once by its owner.
        let _ = unsafe { Box::from_raw(thread) };
    }));
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_set_x(
    thread: *mut IdroidExecThread,
    reg: u32,
    value: u64,
) -> i32 {
    ffi(|| {
        if thread.is_null() {
            return invalid("thread is null");
        }
        if reg > 30 {
            return invalid("x register index must be 0..30");
        }
        // SAFETY: thread is live and exclusively borrowed for this call.
        let th = unsafe { &mut *thread };
        th.state.registers.x[reg as usize] = value;
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_get_x(
    thread: *const IdroidExecThread,
    reg: u32,
    out_value: *mut u64,
) -> i32 {
    ffi(|| {
        if thread.is_null() || out_value.is_null() {
            return invalid("thread or out_value is null");
        }
        if reg > 30 {
            return invalid("x register index must be 0..30");
        }
        // SAFETY: thread is live and not mutated during this call.
        let th = unsafe { &*thread };
        // SAFETY: out_value was checked non-null.
        unsafe { *out_value = th.state.registers.x[reg as usize] };
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_gpr_ptr(
    thread: *mut IdroidExecThread,
    out_value: *mut *mut u64,
) -> i32 {
    ffi(|| {
        if thread.is_null() || out_value.is_null() {
            return invalid("thread or out_value is null");
        }
        // SAFETY: thread is live; the returned pointer aliases its x[31] array, which stays
        // at a fixed address inside the boxed thread for its lifetime.
        let th = unsafe { &mut *thread };
        // SAFETY: out_value was checked non-null.
        unsafe { *out_value = th.state.registers.x.as_mut_ptr() };
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_set_sp(thread: *mut IdroidExecThread, value: u64) -> i32 {
    ffi(|| {
        if thread.is_null() {
            return invalid("thread is null");
        }
        // SAFETY: thread is live and exclusively borrowed for this call.
        unsafe { &mut *thread }.state.registers.sp = value;
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_get_sp(
    thread: *const IdroidExecThread,
    out_value: *mut u64,
) -> i32 {
    ffi(|| {
        if thread.is_null() || out_value.is_null() {
            return invalid("thread or out_value is null");
        }
        // SAFETY: thread is live and out_value was checked non-null.
        unsafe { *out_value = (&*thread).state.registers.sp };
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_set_pc(thread: *mut IdroidExecThread, value: u64) -> i32 {
    ffi(|| {
        if thread.is_null() {
            return invalid("thread is null");
        }
        // SAFETY: thread is live and exclusively borrowed for this call.
        unsafe { &mut *thread }.state.pc = GuestAddress(value);
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_get_pc(
    thread: *const IdroidExecThread,
    out_value: *mut u64,
) -> i32 {
    ffi(|| {
        if thread.is_null() || out_value.is_null() {
            return invalid("thread or out_value is null");
        }
        // SAFETY: thread is live and out_value was checked non-null.
        unsafe { *out_value = (&*thread).state.pc.0 };
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_set_nzcv(thread: *mut IdroidExecThread, value: u32) -> i32 {
    ffi(|| {
        if thread.is_null() {
            return invalid("thread is null");
        }
        // SAFETY: thread is live and exclusively borrowed for this call.
        unsafe { &mut *thread }.state.registers.nzcv = value;
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_get_nzcv(
    thread: *const IdroidExecThread,
    out_value: *mut u32,
) -> i32 {
    ffi(|| {
        if thread.is_null() || out_value.is_null() {
            return invalid("thread or out_value is null");
        }
        // SAFETY: thread is live and out_value was checked non-null.
        unsafe { *out_value = (&*thread).state.registers.nzcv };
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_set_v(
    thread: *mut IdroidExecThread,
    reg: u32,
    low: u64,
    high: u64,
) -> i32 {
    ffi(|| {
        if thread.is_null() {
            return invalid("thread is null");
        }
        if reg > 31 {
            return invalid("v register index must be 0..31");
        }
        // SAFETY: thread is live and exclusively borrowed for this call.
        let th = unsafe { &mut *thread };
        th.state.registers.v[reg as usize] = [low, high];
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_get_v(
    thread: *const IdroidExecThread,
    reg: u32,
    out_low: *mut u64,
    out_high: *mut u64,
) -> i32 {
    ffi(|| {
        if thread.is_null() || out_low.is_null() || out_high.is_null() {
            return invalid("thread or output pointer is null");
        }
        if reg > 31 {
            return invalid("v register index must be 0..31");
        }
        // SAFETY: thread is live and both output pointers were checked non-null.
        let th = unsafe { &*thread };
        let value = th.state.registers.v[reg as usize];
        // SAFETY: out_low and out_high were checked non-null.
        unsafe {
            *out_low = value[0];
            *out_high = value[1];
        }
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_run(
    runtime: *mut IdroidExecRuntime,
    thread: *mut IdroidExecThread,
    has_stop_pc: i32,
    stop_pc: u64,
    block_budget: u64,
    out_stop: *mut IdroidExecStop,
) -> i32 {
    ffi(|| {
        if runtime.is_null() || thread.is_null() || out_stop.is_null() {
            return invalid("runtime, thread or out_stop is null");
        }
        let budget = match usize::try_from(block_budget) {
            Ok(value) => value,
            Err(_) => return invalid("block_budget does not fit usize"),
        };
        // SAFETY: runtime and thread are live, distinct objects; out_stop is non-null.
        // The caller guarantees translated guest code is trusted and only touches
        // memory mapped through idroid_exec_map_memory.
        let rt = unsafe { &mut *runtime };
        let th = unsafe { &mut *thread };
        let stop = if has_stop_pc != 0 {
            Some(GuestAddress(stop_pc))
        } else {
            None
        };
        // SAFETY: the C API contract mirrors BlockRuntime::run's direct-RAM contract:
        // guest addresses equal host addresses for mapped memory and code is trusted.
        let outcome = match unsafe { rt.runtime.run(&mut th.state, stop, budget) } {
            Ok(outcome) => outcome,
            Err(error) => return engine_error(error),
        };
        // SAFETY: out_stop was checked non-null.
        let out = unsafe { &mut *out_stop };
        let blocks = outcome.blocks_executed;
        match &outcome.reason {
            StopReason::StopAddress => {
                fill_stop(out, IDROID_EXEC_STOP_ADDRESS, th.state.pc.0, blocks);
            }
            StopReason::SynchronousTrap { trap } => {
                fill_trap_stop(out, trap, blocks);
            }
            StopReason::BudgetExhausted => {
                fill_stop(out, IDROID_EXEC_STOP_BUDGET, th.state.pc.0, blocks);
            }
            StopReason::Unsupported { detail } => {
                fill_stop(out, IDROID_EXEC_STOP_UNSUPPORTED, th.state.pc.0, blocks);
                set_last_error(detail);
            }
            _ => {
                fill_stop(out, IDROID_EXEC_STOP_OTHER, th.state.pc.0, blocks);
            }
        }
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_last_error() -> *const c_char {
    static EMPTY: &[u8] = b"\0";
    match catch_unwind(|| {
        LAST_ERROR
            .try_with(|cell| match cell.try_borrow() {
                Ok(slot) => slot.as_ptr(),
                Err(_) => EMPTY.as_ptr().cast::<c_char>(),
            })
            .unwrap_or(EMPTY.as_ptr().cast::<c_char>())
    }) {
        Ok(pointer) => pointer,
        Err(_) => EMPTY.as_ptr().cast::<c_char>(),
    }
}
