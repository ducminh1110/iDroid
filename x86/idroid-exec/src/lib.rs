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

use stela_compiler::block::{
    BlockProfile, Features, MAX_BLOCK_INSTRUCTIONS, SynchronousTrap, TrapKind, analyze_and_plan,
};
use stela_compiler::{
    CompileErrorKind, GuestAddress, GuestState, Options, UnsupportedReason,
};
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

// Bit positions match stela_compiler::block::Features constants.
const FEATURE_TABLE: [(u32, Features); 10] = [
    (1 << 0, Features::POINTER_AUTHENTICATION),
    (1 << 1, Features::CLOCK),
    (1 << 2, Features::THREAD_REGISTERS),
    (1 << 3, Features::AMX),
    (1 << 4, Features::SYSTEM),
    (1 << 5, Features::SYSTEM_REGISTERS),
    (1 << 6, Features::FULL_SYSTEM),
    (1 << 7, Features::RESIDENT_LOOPS),
    (1 << 8, Features::CONTEXT),
    (1 << 9, Features::LEAF),
];

fn features_from_mask(mask: u32) -> Result<Features, &'static str> {
    let known = FEATURE_TABLE
        .iter()
        .fold(0u32, |bits, (bit, _)| bits | *bit);
    if mask & !known != 0 {
        return Err("features has unknown bits");
    }
    let mut features = Features::NONE;
    for (bit, feature) in FEATURE_TABLE {
        if mask & bit != 0 {
            features = features.union(feature);
        }
    }
    Ok(features)
}

thread_local! {
    static LAST_ERROR: RefCell<CString> = RefCell::new(CString::new("").expect("empty CString"));
    static LAST_GROUP: RefCell<CString> = RefCell::new(CString::new("").expect("empty CString"));
}

fn clean_cstring(message: &str) -> CString {
    let clean: String = message.chars().map(|c| if c == '\0' { ' ' } else { c }).collect();
    CString::new(clean).unwrap_or_else(|_| CString::new("error").expect("literal CString"))
}

fn set_last_error(message: &str) {
    let value = clean_cstring(message);
    let _ = LAST_ERROR.try_with(|cell| {
        if let Ok(mut slot) = cell.try_borrow_mut() {
            *slot = value.clone();
        }
    });
    let _ = LAST_GROUP.try_with(|cell| {
        if let Ok(mut slot) = cell.try_borrow_mut() {
            *slot = value;
        }
    });
}

fn set_last_group(message: &str) {
    let value = clean_cstring(message);
    let _ = LAST_GROUP.try_with(|cell| {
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
    /// Source snapshots registered through `idroid_exec_register_code`, kept so the
    /// translation probe can ask the compiler about a block without executing it.
    codes: Vec<(u64, Vec<u8>)>,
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

fn runtime_create_impl(
    cache_dir: *const c_char,
    feature_mask: u32,
    out_runtime: *mut *mut IdroidExecRuntime,
) -> i32 {
    if out_runtime.is_null() {
        return invalid("out_runtime is null");
    }
    // SAFETY: out_runtime was checked non-null and points to caller storage.
    unsafe { *out_runtime = ptr::null_mut() };

    let features = match features_from_mask(feature_mask) {
        Ok(features) => features,
        Err(message) => return invalid(message),
    };
    let profile = BlockProfile::new(features);
    let target = stela_compiler::TargetCpu::detect();
    if let Err(error) = Options::new(profile, target).validate() {
        return engine_error(format_args!("unsupported runtime profile: {error}"));
    }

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

    let runtime = BlockRuntime::new_with_profile(1, path.clone(), profile);
    let handle = Box::new(IdroidExecRuntime {
        runtime,
        memory: Vec::new(),
        cache_dir: path,
        cache_owned: owned,
        codes: Vec::new(),
    });
    // SAFETY: handle is a fresh heap allocation whose ownership moves to the caller.
    unsafe { *out_runtime = Box::into_raw(handle) };
    IDROID_EXEC_OK
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_runtime_create(
    cache_dir: *const c_char,
    out_runtime: *mut *mut IdroidExecRuntime,
) -> i32 {
    ffi(|| runtime_create_impl(cache_dir, 0, out_runtime))
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_runtime_create_with_features(
    cache_dir: *const c_char,
    features: u32,
    out_runtime: *mut *mut IdroidExecRuntime,
) -> i32 {
    ffi(|| runtime_create_impl(cache_dir, features, out_runtime))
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
        let snapshot = bytes.clone();
        match rt.runtime.register_code(GuestAddress(base), bytes) {
            Ok(_) => {
                if let Some(slot) = rt.codes.iter_mut().find(|(b, _)| *b == base) {
                    slot.1 = snapshot;
                } else {
                    rt.codes.push((base, snapshot));
                }
                IDROID_EXEC_OK
            }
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

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct IdroidExecBlockInfo {
    pub source_bytes: u64,
    pub error_pc: u64,
    pub error_word: u32,
    pub has_error_word: u32,
    pub successor_count: u32,
    pub system_exit: u32,
    pub successors: [u64; 16],
}

const MAX_SUCCESSORS: usize = 16;

fn empty_block_info() -> IdroidExecBlockInfo {
    IdroidExecBlockInfo {
        source_bytes: 0,
        error_pc: 0,
        error_word: 0,
        has_error_word: 0,
        successor_count: 0,
        system_exit: 0,
        successors: [0; 16],
    }
}

fn read_code_word(bytes: &[u8], base: u64, addr: u64) -> Option<u32> {
    let off = addr.checked_sub(base)?;
    if off % 4 != 0 || off.checked_add(4)? > bytes.len() as u64 {
        return None;
    }
    let off = usize::try_from(off).ok()?;
    Some(u32::from_le_bytes([
        bytes[off],
        bytes[off + 1],
        bytes[off + 2],
        bytes[off + 3],
    ]))
}

fn error_group(kind: &CompileErrorKind, word: Option<u32>) -> String {
    if let CompileErrorKind::Unsupported(reason) = kind {
        let name = match reason {
            UnsupportedReason::HostCapabilityRequired { .. } => "HostCapabilityRequired",
            UnsupportedReason::NumericalRuntimeRequired { .. } => "NumericalRuntimeRequired",
            UnsupportedReason::Instruction { .. } => "Instruction",
            UnsupportedReason::PrivilegedOperation { .. } => "PrivilegedOperation",
            UnsupportedReason::PointerAuthentication { .. } => "PointerAuthentication",
            UnsupportedReason::UnresolvedIndirectTarget { .. } => "UnresolvedIndirectTarget",
            UnsupportedReason::UnresolvedDirectTarget { .. } => "UnresolvedDirectTarget",
            UnsupportedReason::RuntimeGeneratedCode => "RuntimeGeneratedCode",
        };
        if matches!(reason, UnsupportedReason::Instruction { .. })
            && let Some(encoding) = word
        {
            return format!("unsupported ARM64 semantics: {name} word=0x{encoding:08x}");
        }
        return format!("unsupported ARM64 semantics: {name}");
    }
    kind.to_string()
}

fn fill_block_error(
    info: &mut IdroidExecBlockInfo,
    codes: &[(u64, Vec<u8>)],
    base: u64,
    bytes: &[u8],
    block_pc: u64,
    err_pc: u64,
    encoding: Option<u32>,
    kind: &CompileErrorKind,
    detail: &str,
) {
    let mut out = empty_block_info();
    out.error_pc = err_pc;
    let word = encoding
        .or_else(|| read_code_word(bytes, base, err_pc))
        .or_else(|| {
            codes.iter().find_map(|(b, code)| read_code_word(code, *b, err_pc))
        })
        .or_else(|| read_code_word(bytes, base, block_pc));
    if let Some(w) = word {
        out.error_word = w;
        out.has_error_word = 1;
    }
    *info = out;
    set_last_error(detail);
    set_last_group(&error_group(kind, word));
}

/// Translate (compile) the basic block at `pc` from a registered code snapshot without
/// running it. On success fills source extent and static successors; on failure fills the
/// failing instruction's address and word and leaves the error text for
/// `idroid_exec_last_error` / `idroid_exec_last_error_group`.
#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_translate_block(
    runtime: *mut IdroidExecRuntime,
    pc: u64,
    out_info: *mut IdroidExecBlockInfo,
) -> i32 {
    ffi(|| {
        if runtime.is_null() || out_info.is_null() {
            return invalid("runtime or out_info is null");
        }
        // SAFETY: runtime and out_info were checked non-null; out_info is caller storage.
        unsafe { *out_info = empty_block_info() };
        // SAFETY: runtime is live and not mutated during translation.
        let rt = unsafe { &*runtime };
        if pc % 4 != 0 {
            unsafe { (*out_info).error_pc = pc };
            return invalid("pc is not 4-byte aligned");
        }
        let Some((base, bytes)) = rt
            .codes
            .iter()
            .find(|(base, bytes)| pc >= *base && pc - *base < bytes.len() as u64)
        else {
            unsafe { (*out_info).error_pc = pc };
            return invalid("pc is not inside registered code");
        };
        let offset = (pc - *base) as usize;
        if bytes.len() - offset < 4 {
            unsafe { (*out_info).error_pc = pc };
            return invalid("truncated instruction at pc");
        }
        let available = ((bytes.len() - offset) / 4).min(MAX_BLOCK_INSTRUCTIONS) * 4;
        let window = &bytes[offset..offset + available];
        let options = Options::new(rt.runtime.profile(), rt.runtime.target_cpu());
        let (analysis, plan_result) = match analyze_and_plan(window, GuestAddress(pc), &options) {
            Ok(parsed) => parsed,
            Err(error) => {
                let detail = error.to_string();
                let mut info = empty_block_info();
                fill_block_error(
                    &mut info,
                    &rt.codes,
                    *base,
                    bytes,
                    pc,
                    error.pc.0,
                    error.encoding,
                    &error.kind,
                    &detail,
                );
                // SAFETY: out_info was checked non-null.
                unsafe { *out_info = info };
                return IDROID_EXEC_ERR_ENGINE;
            }
        };
        let plan = match plan_result {
            Ok(plan) => plan.with_resident_loops(),
            Err(error) => {
                let detail = error.to_string();
                let kind = error.kind.clone();
                let (err_pc, encoding) = match error.instruction {
                    Some(ctx) => (ctx.address.0, ctx.encoding),
                    None => (pc, None),
                };
                let mut info = empty_block_info();
                fill_block_error(
                    &mut info,
                    &rt.codes,
                    *base,
                    bytes,
                    pc,
                    err_pc,
                    encoding,
                    &kind,
                    &detail,
                );
                // SAFETY: out_info was checked non-null.
                unsafe { *out_info = info };
                return IDROID_EXEC_ERR_ENGINE;
            }
        };
        let block = match plan.compile() {
            Ok(block) => block,
            Err(error) => {
                let detail = error.to_string();
                let kind = error.kind.clone();
                let (err_pc, encoding) = match error.instruction {
                    Some(ctx) => (ctx.address.0, ctx.encoding),
                    None => (pc, None),
                };
                let mut info = empty_block_info();
                fill_block_error(
                    &mut info,
                    &rt.codes,
                    *base,
                    bytes,
                    pc,
                    err_pc,
                    encoding,
                    &kind,
                    &detail,
                );
                // SAFETY: out_info was checked non-null.
                unsafe { *out_info = info };
                return IDROID_EXEC_ERR_ENGINE;
            }
        };
        if block.source_bytes == 0 || block.source_bytes != analysis.source_bytes {
            return engine_error(format_args!(
                "compiled extent {} differs from analysis extent {} at {pc:#x}",
                block.source_bytes, analysis.source_bytes
            ));
        }
        let successors = &analysis.static_successors;
        if successors.len() > MAX_SUCCESSORS {
            return engine_error(format_args!(
                "block at {pc:#x} has {} static successors (maximum {MAX_SUCCESSORS})",
                successors.len()
            ));
        }
        let mut info = empty_block_info();
        info.source_bytes = block.source_bytes as u64;
        info.system_exit = u32::from(analysis.system_instruction.is_some());
        info.successor_count = successors.len() as u32;
        for (index, successor) in successors.iter().enumerate() {
            info.successors[index] = successor.target.0;
        }
        // SAFETY: out_info was checked non-null.
        unsafe { *out_info = info };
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

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_last_error_group() -> *const c_char {
    static EMPTY: &[u8] = b"\0";
    match catch_unwind(|| {
        LAST_GROUP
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
