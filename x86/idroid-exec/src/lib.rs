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
use std::sync::OnceLock;
use std::time::Instant;

use stela_compiler::aarch64::Register;
use stela_compiler::aarch64::exclusive::{
    Data as ExclusiveData, Kind as ExclusiveKind, Operand as ExclusiveOperand,
};
use stela_compiler::aarch64::system::registers::{Direction, RegisterAccess};
use stela_compiler::block::system::SystemOperation;
use stela_compiler::block::{
    BlockProfile, Features, MAX_BLOCK_INSTRUCTIONS, SynchronousTrap, TrapKind, analyze_and_plan,
};
use stela_compiler::{
    CompileErrorKind, GuestAddress, GuestState, Options, UnsupportedReason,
};
use stela_compiler::x86_64::TopByte;
use stela_engine::blocks::{BlockRuntime, StopReason, ThreadState};
use stela_engine::pauth::{Context as PauthContext, Keys as PauthKeys};
use stela_engine::memory::{MemoryRegionSpec, OwnedMemory};
use stela_engine::system::execution::{Boundary, Dispatcher, EntryBoundary, Failure};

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
pub const IDROID_EXEC_STOP_SYSTEM: u32 = 6;
pub const IDROID_EXEC_STOP_PAUTH_REQUIRED: u32 = 7;
pub const IDROID_EXEC_STOP_UNMAPPED: u32 = 8;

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
    /// Host pid that created this runtime. The translation cache directory of
    /// an owned cache is shared by host fork(2) copies (guest processes); only
    /// the process that created it removes it on destroy, so a child that
    /// execs does not delete the parent's still-in-use cache.
    owner_pid: u32,
    /// Source snapshots registered through `idroid_exec_register_code`, kept so the
    /// translation probe can ask the compiler about a block without executing it.
    codes: Vec<(u64, Vec<u8>)>,
}

/// Opaque guest thread state.
pub struct IdroidExecThread {
    state: ThreadState,
}

/// Opaque software pointer-authentication context built from caller-supplied
/// fixed key words (never from a host random source).
pub struct IdroidExecPauthContext {
    context: PauthContext,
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

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct IdroidExecFaultSite {
    pub found: u32,
    pub site_kind: u32,
    pub block_pc: u64,
    pub block_host: u64,
    pub native_offset: u64,
    pub guest_pc: u64,
    pub instruction_word: u32,
    pub reserved: u32,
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

fn guest_register_get(registers: &GuestState, register: Register) -> u64 {
    match register {
        Register::X(index) if usize::from(index) < registers.x.len() => registers.x[usize::from(index)],
        Register::Sp => registers.sp,
        _ => 0,
    }
}

fn guest_register_set(registers: &mut GuestState, register: Register, value: u64) {
    match register {
        Register::X(index) if usize::from(index) < registers.x.len() => {
            registers.x[usize::from(index)] = value;
        }
        Register::Sp => registers.sp = value,
        _ => {}
    }
}

/// SAFFETY: `address` must be a readable direct-RAM guest address for `bytes`
/// bytes (`1`, `2`, `4` or `8`).
unsafe fn read_guest_le(address: u64, bytes: usize) -> u64 {
    let mut buffer = [0u8; 8];
    // SAFETY: caller guarantees the range is readable direct-RAM.
    unsafe { ptr::copy_nonoverlapping(address as *const u8, buffer.as_mut_ptr(), bytes) };
    u64::from_le_bytes(buffer)
}

/// SAFETY: `address` must be a writable direct-RAM guest address for `bytes`
/// bytes (`1`, `2`, `4` or `8`).
unsafe fn write_guest_le(address: u64, bytes: usize, value: u64) {
    let buffer = value.to_le_bytes();
    // SAFETY: caller guarantees the range is writable direct-RAM.
    unsafe { ptr::copy_nonoverlapping(buffer.as_ptr(), address as *mut u8, bytes) };
}

// The only address space the C shim creates (BlockRuntime::new_with_profile(1, ...)).
const HOST_ADDRESS_SPACE: u64 = 1;
const DC_ZVA_BLOCK_BYTES: usize = 64;

static HOST_COUNTER_START: OnceLock<Instant> = OnceLock::new();

/// Host-side System dispatcher for `idroid_exec_run_with_system`.
///
/// It answers a small, explicit register table: S3_6_C15_C1_5 reads as zero
/// and ignores writes (matching kernel/signals.cpp emulate_sysreg), and the
/// architectural/Apple counter selectors return a strictly increasing host
/// monotonic value. Every other register is an error, never a fabricated
/// value. Barriers and hints complete as no-ops; DC ZVA clears its 64-byte
/// block. Guest exceptions and unhandled System operations stop the run with a
/// backend failure carrying the instruction and PC.
struct HostSystemDispatcher {
    last_counter: u64,
    tco: bool,
    /// 64-byte reservation granule of the last exclusive load (Stela engine
    /// exclusive.rs uses CTR_EL0.ERG=64; a store-exclusive passes once in the
    /// same granule and clears the monitor).
    exclusive: Option<u64>,
    /// Set when a guest SVC stops the run so the caller sees a trap stop.
    pending_svc: Option<(u32, u64, u64)>,
}

impl HostSystemDispatcher {
    fn new() -> Self {
        let _ = HOST_COUNTER_START.get_or_init(Instant::now);
        Self {
            last_counter: 0,
            tco: false,
            exclusive: None,
            pending_svc: None,
        }
    }

    fn counter(&mut self) -> u64 {
        let now = HOST_COUNTER_START
            .get()
            .map(|start| start.elapsed().as_nanos() as u64)
            .unwrap_or(0);
        let value = if now > self.last_counter {
            now
        } else {
            self.last_counter.wrapping_add(1)
        };
        self.last_counter = value;
        value
    }

    fn complete_register(
        &mut self,
        access: RegisterAccess,
        registers: &mut GuestState,
        pc: u64,
        word: u32,
    ) -> Result<(), Failure> {
        let encoding = access.encoding();
        let selector = (encoding.op0(), encoding.op1(), encoding.crn(), encoding.crm(), encoding.op2());
        let rt = access.rt();
        let source = if rt == 31 { 0 } else { registers.x[rt as usize] };
        let is_read = access.direction() == Direction::Read;
        let value = match selector {
            // S3_6_C15_C1_5: Apple SPRR/TPRO permission register. No-op write,
            // read returns zero, as kernel/signals.cpp emulate_sysreg does.
            (3, 6, 15, 1, 5) => {
                if !is_read {
                    return Ok(());
                }
                0
            }
            // TPIDR_EL0 is the host ThreadHost* on the native backend and guest
            // reads are rewritten to mov xzr (kernel/loader.cpp:868); model the
            // same guest-visible value 0. Writes would clobber that host state
            // natively and are not modeled here.
            (3, 3, 13, 0, 2) => {
                if !is_read {
                    return Err(Failure::Backend(format!(
                        "write to TPIDR_EL0 at pc={pc:#x} word={word:#010x} is not modeled"
                    )));
                }
                0
            }
            // TPIDRRO_EL0 is the guest thread pointer; the native rewrite turns
            // reads into mov xN, x18 (kernel/loader.cpp:867). The platform call
            // sets x18 (kernel/trap.cpp:69-74).
            (3, 3, 13, 0, 3) => {
                if !is_read {
                    return Err(Failure::Backend(format!(
                        "write to read-only TPIDRRO_EL0 at pc={pc:#x} word={word:#010x}"
                    )));
                }
                registers.x[18]
            }
            // FPCR (S3_3_C4_C4_0) and FPSR (S3_3_C4_C4_1): architectural
            // floating-point control/status words Stela keeps in GuestState.
            // Masks follow stela-compiler/src/aarch64/fp_register.rs
            // (FPCR_ACCESS_MASK 0x07c89f07, FPSR_ACCESS_MASK 0x0800009f).
            (3, 3, 4, 4, 0) => {
                const MASK: u32 = 0x07c8_9f07;
                if is_read {
                    u64::from(registers.fpcr & MASK)
                } else {
                    registers.fpcr = source as u32 & MASK;
                    return Ok(());
                }
            }
            (3, 3, 4, 4, 1) => {
                const MASK: u32 = 0x0800_009f;
                if is_read {
                    u64::from(registers.fpsr & MASK)
                } else {
                    registers.fpsr = source as u32 & MASK;
                    return Ok(());
                }
            }
            // CNTVCTSS_EL0 and the other counter selectors handled natively by
            // Stela's timer/clock paths. Reads take a host monotonic sample.
            (3, 3, 14, 0, 6) | (3, 3, 14, 0, 2) | (3, 3, 14, 0, 1) | (3, 4, 15, 10, 6) => {
                if !is_read {
                    return Err(Failure::Backend(format!(
                        "write to read-only system register S3_{}_C{}_C{}_{} at pc={:#x} word={:#010x}",
                        encoding.op0(), encoding.crn(), encoding.crm(), encoding.op2(), pc, word
                    )));
                }
                self.counter()
            }
            (op0, op1, crn, crm, op2) => {
                return Err(Failure::Backend(format!(
                    "unknown system register S3_{op0}_C{crn}_C{crm}_{op2} (op0={op0}, op1={op1}, rt={rt}) at pc={pc:#x} word={word:#010x}"
                )));
            }
        };
        if is_read {
            if rt != 31 {
                registers.x[rt as usize] = value;
            }
        } else {
            let _ = source;
        }
        Ok(())
    }
}

impl Dispatcher for HostSystemDispatcher {
    fn address_space(&self) -> u64 {
        HOST_ADDRESS_SPACE
    }

    fn validate_entry(
        &mut self,
        boundary: &EntryBoundary,
        source: &[u8],
        _registers: &GuestState,
    ) -> Result<(), Failure> {
        if boundary.address_space() != HOST_ADDRESS_SPACE {
            return Err(Failure::WrongAddressSpace);
        }
        if source.len() < 4 || !source.len().is_multiple_of(4) {
            return Err(Failure::Backend(format!(
                "invalid System entry source length {} at pc={:#x}",
                source.len(),
                boundary.entry().0
            )));
        }
        Ok(())
    }

    fn complete(
        &mut self,
        boundary: Boundary,
        registers: &mut GuestState,
    ) -> Result<GuestAddress, Failure> {
        let instruction = boundary.instruction();
        let pc = instruction.instruction_pc.0;
        let word = instruction.word;
        let next = instruction.next_pc;
        match instruction.operation {
            SystemOperation::Register(access) => {
                self.complete_register(access, registers, pc, word)?;
                Ok(next)
            }
            SystemOperation::PstateImmediate(encoding) => {
                if encoding.op0() == 0
                    && encoding.op1() == 3
                    && encoding.crn() == 4
                    && encoding.op2() == 4
                {
                    // PSTATE.TCO (tag-checking override): retain the bit.
                    self.tco = encoding.crm() & 1 != 0;
                    Ok(next)
                } else {
                    Err(Failure::Backend(format!(
                        "unhandled PSTATE immediate op0={} op1={} crn={} crm={} op2={} at pc={:#x} word={:#010x}",
                        encoding.op0(), encoding.op1(), encoding.crn(), encoding.crm(), encoding.op2(), pc, word
                    )))
                }
            }
            SystemOperation::InstructionSynchronization { .. } => {
                // ISB is a hint barrier at EL0; every block exit/entry here is
                // already serialized, so it completes without further action.
                Ok(next)
            }
            SystemOperation::Synchronization(_) | SystemOperation::SendEvent { .. } => {
                // DSB/DMB/SSBB/CSDB/SEV-style barriers and hints: the host's
                // coherent memory and the dispatcher loop satisfy them.
                Ok(next)
            }
            SystemOperation::Maintenance(access) => {
                let encoding = access.encoding();
                if access.direction() == Direction::Write
                    && encoding.op0() == 1
                    && encoding.op1() == 3
                    && encoding.crn() == 7
                    && encoding.crm() == 4
                    && encoding.op2() == 1
                {
                    // DC ZVA: clear the 64-byte block at Xt. The direct-RAM
                    // profile makes guest addresses host addresses.
                    let rt = access.rt();
                    if rt < 31 {
                        let address = registers.x[rt as usize];
                        if !address.is_multiple_of(DC_ZVA_BLOCK_BYTES as u64) {
                            return Err(Failure::Backend(format!(
                                "DC ZVA unaligned address {address:#x} at pc={pc:#x} word={word:#010x}"
                            )));
                        }
                        // SAFETY: the runtime's direct-RAM contract requires the
                        // guest address to be a mapped, writable host address.
                        unsafe { ptr::write_bytes(address as *mut u8, 0, DC_ZVA_BLOCK_BYTES) };
                    }
                    Ok(next)
                } else {
                    Err(Failure::Backend(format!(
                        "unsupported maintenance system instruction op0={} op1={} crn={} crm={} op2={} at pc={pc:#x} word={word:#010x}",
                        encoding.op0(), encoding.op1(), encoding.crn(), encoding.crm(), encoding.op2()
                    )))
                }
            }
            SystemOperation::Wait { .. } => Err(Failure::Backend(format!(
                "blocking WAIT instruction is not serviced by the host dispatcher at pc={pc:#x} word={word:#010x}"
            ))),
            SystemOperation::Exception(operation) => {
                if let stela_compiler::aarch64::system::exception::Operation::SupervisorCall {
                    immediate,
                } = operation
                {
                    self.pending_svc = Some((u32::from(immediate), pc, next.0));
                    return Err(Failure::Backend(format!(
                        "guest supervisor call at pc={pc:#x} word={word:#010x}"
                    )));
                }
                Err(Failure::Backend(format!(
                    "guest exception {operation:?} at pc={pc:#x} word={word:#010x}"
                )))
            }
            SystemOperation::Exclusive(Ok(operand)) => {
                // Single-agent exclusive monitor over direct RAM, matching
                // stela-engine's machine/engine/exclusive.rs: a 64-byte
                // reservation granule set by a load (or pair), consumed once by
                // a store in the same granule, cleared by CLREX.
                match operand {
                    ExclusiveOperand::Clear => {
                        self.exclusive = None;
                        Ok(next)
                    }
                    ExclusiveOperand::Transfer {
                        element_bytes,
                        base,
                        data,
                        kind,
                    } => {
                        let address = guest_register_get(registers, base);
                        let element_bytes = usize::from(element_bytes);
                        let registers_in = match data {
                            ExclusiveData::Scalar(register) => [Some(register), None],
                            ExclusiveData::Pair(pair) => [Some(pair[0]), Some(pair[1])],
                        };
                        let count = registers_in.iter().flatten().count();
                        let size = element_bytes
                            .checked_mul(count)
                            .ok_or_else(|| Failure::Backend(format!(
                                "exclusive size overflow at pc={pc:#x}"
                            )))?;
                        let last = address
                            .checked_add(size as u64 - 1)
                            .ok_or_else(|| Failure::Backend(format!(
                                "exclusive address overflow at pc={pc:#x}"
                            )))?;
                        let granule = address & !63u64;
                        match kind {
                            ExclusiveKind::Load { .. } => {
                                for (index, register) in
                                    registers_in.iter().enumerate().filter_map(|(i, r)| r.map(|r| (i, r)))
                                {
                                    let at = address + (index * element_bytes) as u64;
                                    // SAFETY: direct-RAM contract: guest addresses equal
                                    // host addresses and the guest mapped readable memory.
                                    let value = unsafe { read_guest_le(at, element_bytes) };
                                    guest_register_set(registers, register, value);
                                }
                                self.exclusive = Some(granule);
                                Ok(next)
                            }
                            ExclusiveKind::Store { status, .. } => {
                                let passed = self.exclusive == Some(granule) && last & !63u64 == granule;
                                self.exclusive = None;
                                if passed {
                                    for (index, register) in
                                        registers_in.iter().enumerate().filter_map(|(i, r)| r.map(|r| (i, r)))
                                    {
                                        let at = address + (index * element_bytes) as u64;
                                        let value = guest_register_get(registers, register);
                                        // SAFETY: direct-RAM contract: guest addresses equal
                                        // host addresses and the guest mapped writable memory.
                                        unsafe { write_guest_le(at, element_bytes, value) };
                                    }
                                }
                                guest_register_set(registers, status, u64::from(!passed));
                                Ok(next)
                            }
                        }
                    }
                }
            }
            SystemOperation::Exclusive(Err(constrained)) => Err(Failure::Backend(format!(
                "constrained-unpredictable exclusive {constrained:?} at pc={pc:#x} word={word:#010x}"
            ))),
            other => Err(Failure::Backend(format!(
                "unhandled System operation {other:?} at pc={pc:#x} word={word:#010x}"
            ))),
        }
    }
}

fn failure_text(failure: &Failure) -> String {
    match failure {
        Failure::Backend(message) => format!("backend: {message}"),
        Failure::Unsupported(message) => format!("unsupported: {message}"),
        other => format!("{other:?}"),
    }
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

    let mut runtime = BlockRuntime::new_with_profile(1, path.clone(), profile);
    if profile == BlockProfile::new(Features::SYSTEM_MODE) {
        // The translated guest is EL0 code running with TBI0 on: generated
        // memory checks ignore the top byte of lower-range addresses.
        runtime = runtime.with_top_byte(TopByte::Lower);
    }
    let handle = Box::new(IdroidExecRuntime {
        runtime,
        memory: Vec::new(),
        cache_dir: path,
        cache_owned: owned,
        owner_pid: std::process::id(),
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
        if handle.cache_owned && handle.owner_pid == std::process::id() {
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

/// Register an executable code range for execution only, without keeping the
/// extra probe snapshot used by `idroid_exec_translate_block`. The bytes are
/// still copied once into Stela's owned immutable `CodeRegion` snapshot
/// (BlockRuntime::register_code takes Vec<u8>).
#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_register_code_runtime(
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

/// Create a PA context for `address_space` from eight u64 key words:
/// IA_lo, IA_hi, IB_lo, IB_hi, DA_lo, DA_hi, DB_lo, DB_hi. The caller supplies
/// the fixed keys explicitly; this shim never invents or reads host randomness.
#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_pauth_context_create(
    address_space: u64,
    key_words: *const u64,
    out_context: *mut *mut IdroidExecPauthContext,
) -> i32 {
    ffi(|| {
        if out_context.is_null() {
            return invalid("out_context is null");
        }
        // SAFETY: out_context was checked non-null and points to caller storage.
        unsafe { *out_context = ptr::null_mut() };
        if key_words.is_null() {
            return invalid("key_words is null");
        }
        // SAFETY: key_words is non-null and the API contract requires 8 readable u64s.
        let words = unsafe { slice::from_raw_parts(key_words, 8) };
        let ia = [words[0], words[1]];
        let ib = [words[2], words[3]];
        let da = [words[4], words[5]];
        let db = [words[6], words[7]];
        let context = PauthContext::new(address_space, PauthKeys::from_words(ia, ib, da, db));
        let handle = Box::new(IdroidExecPauthContext { context });
        // SAFETY: handle is a fresh heap allocation whose ownership moves to the caller.
        unsafe { *out_context = Box::into_raw(handle) };
        IDROID_EXEC_OK
    })
}

/// Create a PA context with the four address-authentication keys disabled,
/// matching the native backend when PA keys are off (`kernel/signals.cpp`) or
/// the host has no PAuth and `kernel/isa_compat.cpp` emulates the plain forms.
/// PAC/AUT/XPAC are no-ops; authenticated branches, returns and loads take
/// their unauthenticated forms and never poison the target.
#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_pauth_context_create_disabled(
    address_space: u64,
    out_context: *mut *mut IdroidExecPauthContext,
) -> i32 {
    ffi(|| {
        if out_context.is_null() {
            return invalid("out_context is null");
        }
        // SAFETY: out_context was checked non-null and points to caller storage.
        unsafe { *out_context = ptr::null_mut() };
        let context = PauthContext::new(address_space, PauthKeys::disabled())
            .with_address_keys_disabled();
        let handle = Box::new(IdroidExecPauthContext { context });
        // SAFETY: handle is a fresh heap allocation whose ownership moves to the caller.
        unsafe { *out_context = Box::into_raw(handle) };
        IDROID_EXEC_OK
    })
}

/// Create a PA context with the four address-authentication keys disabled but
/// an explicit software PACGA (generic) key from two caller-supplied u64 words
/// (`KeyLo`, `KeyHi`), matching the native backend's random generic key in
/// `kernel/isa_compat.cpp`. PACGA instructions then compute their opaque code
/// with the supplied key; address PAC/AUT/XPAC stay no-ops.
#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_pauth_context_create_disabled_with_generic_key(
    address_space: u64,
    generic_key_words: *const u64,
    out_context: *mut *mut IdroidExecPauthContext,
) -> i32 {
    ffi(|| {
        if out_context.is_null() {
            return invalid("out_context is null");
        }
        // SAFETY: out_context was checked non-null and points to caller storage.
        unsafe { *out_context = ptr::null_mut() };
        if generic_key_words.is_null() {
            return invalid("generic_key_words is null");
        }
        // SAFETY: generic_key_words is non-null and the API contract requires 2 readable u64s.
        let words = unsafe { slice::from_raw_parts(generic_key_words, 2) };
        let context = PauthContext::new(
            address_space,
            PauthKeys::disabled().with_generic_words([words[0], words[1]]),
        )
        .with_address_keys_disabled();
        let handle = Box::new(IdroidExecPauthContext { context });
        // SAFETY: handle is a fresh heap allocation whose ownership moves to the caller.
        unsafe { *out_context = Box::into_raw(handle) };
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_pauth_context_destroy(context: *mut IdroidExecPauthContext) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if context.is_null() {
            return;
        }
        // SAFETY: context came from Box::into_raw in idroid_exec_pauth_context_create
        // and is destroyed exactly once by its owner.
        let _ = unsafe { Box::from_raw(context) };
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
pub extern "C" fn idroid_exec_set_fpsr(thread: *mut IdroidExecThread, value: u32) -> i32 {
    ffi(|| {
        if thread.is_null() {
            return invalid("thread is null");
        }
        // SAFETY: thread is live and exclusively borrowed for this call.
        unsafe { &mut *thread }.state.registers.fpsr = value;
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_get_fpsr(
    thread: *const IdroidExecThread,
    out_value: *mut u32,
) -> i32 {
    ffi(|| {
        if thread.is_null() || out_value.is_null() {
            return invalid("thread or out_value is null");
        }
        // SAFETY: thread is live and out_value was checked non-null.
        unsafe { *out_value = (&*thread).state.registers.fpsr };
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_set_fpcr(thread: *mut IdroidExecThread, value: u32) -> i32 {
    ffi(|| {
        if thread.is_null() {
            return invalid("thread is null");
        }
        // SAFETY: thread is live and exclusively borrowed for this call.
        unsafe { &mut *thread }.state.registers.fpcr = value;
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_get_fpcr(
    thread: *const IdroidExecThread,
    out_value: *mut u32,
) -> i32 {
    ffi(|| {
        if thread.is_null() || out_value.is_null() {
            return invalid("thread or out_value is null");
        }
        // SAFETY: thread is live and out_value was checked non-null.
        unsafe { *out_value = (&*thread).state.registers.fpcr };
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
            StopReason::UnmappedTarget => {
                fill_stop(out, IDROID_EXEC_STOP_UNMAPPED, th.state.pc.0, blocks);
            }
            _ => {
                fill_stop(out, IDROID_EXEC_STOP_OTHER, th.state.pc.0, blocks);
            }
        }
        IDROID_EXEC_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_run_with_system(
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
        let mut dispatcher = HostSystemDispatcher::new();
        // SAFETY: the direct-RAM contract is the same as for idroid_exec_run, and the
        // dispatcher owns the System-register/maintenance effects for this run.
        let outcome = match unsafe {
            rt.runtime
                .run_with_system(&mut th.state, stop, budget, &mut dispatcher)
        } {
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
            StopReason::UnmappedTarget => {
                fill_stop(out, IDROID_EXEC_STOP_UNMAPPED, th.state.pc.0, blocks);
            }
            StopReason::SystemFailure { instruction, failure } => {
                if let Some((immediate, trapping, ret)) = dispatcher.pending_svc.take() {
                    *out = IdroidExecStop {
                        reason: IDROID_EXEC_STOP_SVC,
                        trap_kind: IDROID_EXEC_TRAP_SVC,
                        svc_immediate: immediate,
                        trapping_pc: trapping,
                        exception_return_pc: ret,
                        blocks_executed: blocks as u64,
                        ..IdroidExecStop::default()
                    };
                    set_last_error("");
                } else {
                    *out = IdroidExecStop {
                        reason: IDROID_EXEC_STOP_SYSTEM,
                        trapping_pc: instruction.instruction_pc.0,
                        exception_return_pc: instruction.next_pc.0,
                        blocks_executed: blocks as u64,
                        ..IdroidExecStop::default()
                    };
                    set_last_error(&format!(
                        "System instruction at pc={:#x} word={:#010x} failed: {}",
                        instruction.instruction_pc.0,
                        instruction.word,
                        failure_text(failure)
                    ));
                }
            }
            StopReason::SystemEntryFailure { instruction_pc, word, failure } => {
                *out = IdroidExecStop {
                    reason: IDROID_EXEC_STOP_SYSTEM,
                    trapping_pc: instruction_pc.0,
                    blocks_executed: blocks as u64,
                    ..IdroidExecStop::default()
                };
                set_last_error(&format!(
                    "System entry check at pc={:#x} word={:#010x} failed: {}",
                    instruction_pc.0,
                    word,
                    failure_text(failure)
                ));
            }
            StopReason::SystemContextRequired { instruction_pc } => {
                *out = IdroidExecStop {
                    reason: IDROID_EXEC_STOP_SYSTEM,
                    trapping_pc: instruction_pc.0,
                    blocks_executed: blocks as u64,
                    ..IdroidExecStop::default()
                };
                set_last_error(&format!(
                    "System execution context required at pc={:#x}",
                    instruction_pc.0
                ));
            }
            StopReason::PointerAuthenticationRequired { instruction } => {
                *out = IdroidExecStop {
                    reason: IDROID_EXEC_STOP_PAUTH_REQUIRED,
                    trapping_pc: instruction.instruction_pc.0,
                    exception_return_pc: instruction.next_pc.0,
                    blocks_executed: blocks as u64,
                    ..IdroidExecStop::default()
                };
                set_last_error(&format!(
                    "pointer-authentication helper exit at pc={:#x} next_pc={:#x}: operation={:?} (run_with_system supplies no PA context)",
                    instruction.instruction_pc.0,
                    instruction.next_pc.0,
                    instruction.operation
                ));
            }
            StopReason::PointerAuthenticationUnsupported { instruction, detail } => {
                *out = IdroidExecStop {
                    reason: IDROID_EXEC_STOP_PAUTH_REQUIRED,
                    trapping_pc: instruction.instruction_pc.0,
                    exception_return_pc: instruction.next_pc.0,
                    blocks_executed: blocks as u64,
                    ..IdroidExecStop::default()
                };
                set_last_error(&format!(
                    "pointer-authentication unsupported at pc={:#x}: {detail}",
                    instruction.instruction_pc.0
                ));
            }
            StopReason::PointerAuthenticationPoisonedBranch {
                instruction,
                poisoned_target,
            }
            | StopReason::PointerAuthenticationPoisonedReturn {
                instruction,
                poisoned_target,
            } => {
                *out = IdroidExecStop {
                    reason: IDROID_EXEC_STOP_OTHER,
                    trapping_pc: instruction.instruction_pc.0,
                    exception_return_pc: poisoned_target.0,
                    blocks_executed: blocks as u64,
                    ..IdroidExecStop::default()
                };
                set_last_error(&format!(
                    "unhandled stop reason: poisoned authenticated transfer at pc={:#x} target={:#x}",
                    instruction.instruction_pc.0, poisoned_target.0
                ));
            }
            other => {
                fill_stop(out, IDROID_EXEC_STOP_OTHER, th.state.pc.0, blocks);
                set_last_error(&format!("unhandled stop reason: {other:?}"));
            }
        }
        IDROID_EXEC_OK
    })
}

/// Run with both the software PA context and the System dispatcher.
/// Same run contract as idroid_exec_run_with_system, with PA helper exits
/// completed by `pauth_context` and System exits by the host dispatcher.
#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_run_with_system_and_pauth(
    runtime: *mut IdroidExecRuntime,
    thread: *mut IdroidExecThread,
    pauth_context: *const IdroidExecPauthContext,
    has_stop_pc: i32,
    stop_pc: u64,
    block_budget: u64,
    out_stop: *mut IdroidExecStop,
) -> i32 {
    ffi(|| {
        if runtime.is_null() || thread.is_null() || pauth_context.is_null() || out_stop.is_null() {
            return invalid("runtime, thread, pauth_context or out_stop is null");
        }
        let budget = match usize::try_from(block_budget) {
            Ok(value) => value,
            Err(_) => return invalid("block_budget does not fit usize"),
        };
        // SAFETY: runtime, thread and pauth_context are live, distinct objects;
        // out_stop is non-null. The caller guarantees translated guest code is
        // trusted and only touches memory mapped through idroid_exec_map_memory.
        let rt = unsafe { &mut *runtime };
        let th = unsafe { &mut *thread };
        let pauth = unsafe { &*pauth_context };
        let stop = if has_stop_pc != 0 {
            Some(GuestAddress(stop_pc))
        } else {
            None
        };
        let mut dispatcher = HostSystemDispatcher::new();
        // SAFETY: the direct-RAM contract is the same as for idroid_exec_run; the
        // PA context owns PAC effects and the dispatcher owns System effects.
        let outcome = match unsafe {
            rt.runtime.run_with_system_and_pauth(
                &mut th.state,
                stop,
                budget,
                &pauth.context,
                &mut dispatcher,
            )
        } {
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
            StopReason::UnmappedTarget => {
                fill_stop(out, IDROID_EXEC_STOP_UNMAPPED, th.state.pc.0, blocks);
            }
            StopReason::SystemFailure { instruction, failure } => {
                if let Some((immediate, trapping, ret)) = dispatcher.pending_svc.take() {
                    *out = IdroidExecStop {
                        reason: IDROID_EXEC_STOP_SVC,
                        trap_kind: IDROID_EXEC_TRAP_SVC,
                        svc_immediate: immediate,
                        trapping_pc: trapping,
                        exception_return_pc: ret,
                        blocks_executed: blocks as u64,
                        ..IdroidExecStop::default()
                    };
                    set_last_error("");
                } else {
                    *out = IdroidExecStop {
                        reason: IDROID_EXEC_STOP_SYSTEM,
                        trapping_pc: instruction.instruction_pc.0,
                        exception_return_pc: instruction.next_pc.0,
                        blocks_executed: blocks as u64,
                        ..IdroidExecStop::default()
                    };
                    set_last_error(&format!(
                        "System instruction at pc={:#x} word={:#010x} failed: {}",
                        instruction.instruction_pc.0,
                        instruction.word,
                        failure_text(failure)
                    ));
                }
            }
            StopReason::SystemEntryFailure { instruction_pc, word, failure } => {
                *out = IdroidExecStop {
                    reason: IDROID_EXEC_STOP_SYSTEM,
                    trapping_pc: instruction_pc.0,
                    blocks_executed: blocks as u64,
                    ..IdroidExecStop::default()
                };
                set_last_error(&format!(
                    "System entry check at pc={:#x} word={:#010x} failed: {}",
                    instruction_pc.0,
                    word,
                    failure_text(failure)
                ));
            }
            StopReason::SystemContextRequired { instruction_pc } => {
                *out = IdroidExecStop {
                    reason: IDROID_EXEC_STOP_SYSTEM,
                    trapping_pc: instruction_pc.0,
                    blocks_executed: blocks as u64,
                    ..IdroidExecStop::default()
                };
                set_last_error(&format!(
                    "System execution context required at pc={:#x}",
                    instruction_pc.0
                ));
            }
            StopReason::PointerAuthenticationRequired { instruction } => {
                *out = IdroidExecStop {
                    reason: IDROID_EXEC_STOP_PAUTH_REQUIRED,
                    trapping_pc: instruction.instruction_pc.0,
                    exception_return_pc: instruction.next_pc.0,
                    blocks_executed: blocks as u64,
                    ..IdroidExecStop::default()
                };
                set_last_error(&format!(
                    "pointer-authentication helper exit at pc={:#x} next_pc={:#x}: operation={:?} (no PA context)",
                    instruction.instruction_pc.0,
                    instruction.next_pc.0,
                    instruction.operation
                ));
            }
            StopReason::PointerAuthenticationUnsupported { instruction, detail } => {
                *out = IdroidExecStop {
                    reason: IDROID_EXEC_STOP_PAUTH_REQUIRED,
                    trapping_pc: instruction.instruction_pc.0,
                    exception_return_pc: instruction.next_pc.0,
                    blocks_executed: blocks as u64,
                    ..IdroidExecStop::default()
                };
                set_last_error(&format!(
                    "pointer-authentication unsupported at pc={:#x}: {detail}",
                    instruction.instruction_pc.0
                ));
            }
            StopReason::PointerAuthenticationPoisonedBranch {
                instruction,
                poisoned_target,
            }
            | StopReason::PointerAuthenticationPoisonedReturn {
                instruction,
                poisoned_target,
            } => {
                *out = IdroidExecStop {
                    reason: IDROID_EXEC_STOP_OTHER,
                    trapping_pc: instruction.instruction_pc.0,
                    exception_return_pc: poisoned_target.0,
                    blocks_executed: blocks as u64,
                    ..IdroidExecStop::default()
                };
                set_last_error(&format!(
                    "unhandled stop reason: poisoned authenticated transfer at pc={:#x} target={:#x}",
                    instruction.instruction_pc.0, poisoned_target.0
                ));
            }
            other => {
                fill_stop(out, IDROID_EXEC_STOP_OTHER, th.state.pc.0, blocks);
                set_last_error(&format!("unhandled stop reason: {other:?}"));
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
        let base_options = Options::new(rt.runtime.profile(), rt.runtime.target_cpu());
        let options = base_options
            .with_memory_checks(base_options.memory_checks().with_top_byte(rt.runtime.top_byte()));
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

/// Diagnose a host address inside translated code using the runtime's loaded
/// block mappings and recovery rows. Diagnostic only.
#[unsafe(no_mangle)]
pub extern "C" fn idroid_exec_diagnose_host_fault(
    runtime: *mut IdroidExecRuntime,
    host_address: u64,
    out_site: *mut IdroidExecFaultSite,
) -> i32 {
    ffi(|| {
        if runtime.is_null() || out_site.is_null() {
            return invalid("runtime or out_site is null");
        }
        // SAFETY: the caller passes live pointers and the runtime is not being
        // mutated concurrently (single-threaded fault handling on this host thread).
        let rt = unsafe { &*runtime };
        let site = match rt.runtime.diagnose_host_fault(host_address) {
            Ok(Some(site)) => site,
            Ok(None) => {
                // SAFETY: out_site was checked non-null.
                unsafe { *out_site = IdroidExecFaultSite::default() };
                return IDROID_EXEC_OK;
            }
            Err(error) => return engine_error(error),
        };
        // SAFETY: out_site was checked non-null.
        unsafe {
            *out_site = IdroidExecFaultSite {
                found: 1,
                site_kind: site.site_kind,
                block_pc: site.block_pc,
                block_host: site.block_host,
                native_offset: site.native_offset as u64,
                guest_pc: site.guest_pc,
                instruction_word: site.instruction_word,
                reserved: 0,
            }
        };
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
