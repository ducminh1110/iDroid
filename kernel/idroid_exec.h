// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef IDROID_EXEC_H
#define IDROID_EXEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Error codes returned by the translator shim. IDROID_EXEC_OK is zero;
// every other value is a failure and leaves a message for
// idroid_exec_last_error().
#define IDROID_EXEC_OK          0
#define IDROID_EXEC_ERR_INVALID (-1)
#define IDROID_EXEC_ERR_ENGINE  (-2)
#define IDROID_EXEC_ERR_PANIC   (-3)

// idroid_exec_stop.reason values.
#define IDROID_EXEC_STOP_ADDRESS     0u
#define IDROID_EXEC_STOP_SVC         1u
#define IDROID_EXEC_STOP_BRK         2u
#define IDROID_EXEC_STOP_BUDGET      3u
#define IDROID_EXEC_STOP_UNSUPPORTED 4u
#define IDROID_EXEC_STOP_OTHER       5u
// A System-class instruction failed in the host dispatcher, or a System entry
// check failed; idroid_exec_last_error() carries the reason (for example an
// unknown system register).
#define IDROID_EXEC_STOP_SYSTEM         6u
// A pointer-authentication helper exit was reached without a PA context (the
// runtime was entered through idroid_exec_run_with_system, which supplies only
// the System dispatcher); idroid_exec_last_error() names the instruction.
#define IDROID_EXEC_STOP_PAUTH_REQUIRED 7u
// PC is not inside any code region registered with the runtime (Stela's
// StopReason::UnmappedTarget). The caller can register the code containing
// trapping_pc/current pc and resume.
#define IDROID_EXEC_STOP_UNMAPPED       8u

// idroid_exec_stop.trap_kind values.
#define IDROID_EXEC_TRAP_NONE 0u
#define IDROID_EXEC_TRAP_SVC  1u
#define IDROID_EXEC_TRAP_BRK  2u

// Guest memory permission bits for idroid_exec_map_memory.
#define IDROID_EXEC_MEM_READ  1u
#define IDROID_EXEC_MEM_WRITE 2u
#define IDROID_EXEC_MEM_EXEC  4u

// The single guest address space created by the shim's BlockRuntime.
#define IDROID_EXEC_ADDRESS_SPACE 1ull

typedef struct IdroidExecRuntime IdroidExecRuntime;
typedef struct IdroidExecThread IdroidExecThread;
typedef struct IdroidExecPauthContext IdroidExecPauthContext;

typedef struct IdroidExecStop {
  uint32_t reason;
  uint32_t trap_kind;
  uint32_t svc_immediate;
  uint32_t reserved;
  uint64_t trapping_pc;
  uint64_t exception_return_pc;
  uint64_t blocks_executed;
} IdroidExecStop;

#if defined(IDROID_X86_TRANSLATOR)
// Diagnostic description of a host address inside a loaded block's native
// code: the guest instruction PC and word of the recovery site covering it.
// site_kind is the Stela RecoverySiteKind tag (2 = GuestCheck).
typedef struct IdroidExecFaultSite {
  uint32_t found;
  uint32_t site_kind;
  uint64_t block_pc;
  uint64_t block_host;
  uint64_t native_offset;
  uint64_t guest_pc;
  uint32_t instruction_word;
  uint32_t reserved;
} IdroidExecFaultSite;
#endif

// Create a translator runtime. cache_dir may be NULL to create and remove a
// private cache directory in the current working directory.
int idroid_exec_runtime_create(const char* cache_dir, IdroidExecRuntime** out_runtime);
// Create a translator runtime whose Stela block profile enables the selected
// services (stela_compiler::block::Features bits). features == 0 is the same
// ordinary profile as idroid_exec_runtime_create.
#define IDROID_EXEC_FEATURE_POINTER_AUTHENTICATION (1u << 0)
#define IDROID_EXEC_FEATURE_CLOCK                  (1u << 1)
#define IDROID_EXEC_FEATURE_THREAD_REGISTERS       (1u << 2)
#define IDROID_EXEC_FEATURE_AMX                    (1u << 3)
#define IDROID_EXEC_FEATURE_SYSTEM                 (1u << 4)
#define IDROID_EXEC_FEATURE_SYSTEM_REGISTERS       (1u << 5)
#define IDROID_EXEC_FEATURE_FULL_SYSTEM            (1u << 6)
#define IDROID_EXEC_FEATURE_RESIDENT_LOOPS         (1u << 7)
#define IDROID_EXEC_FEATURE_CONTEXT                (1u << 8)
#define IDROID_EXEC_FEATURE_LEAF                   (1u << 9)
// Stela's Features::SYSTEM_MODE: FULL_SYSTEM | SYSTEM | SYSTEM_REGISTERS |
// POINTER_AUTHENTICATION | AMX (stela-compiler/src/block/features.rs:50-54).
#define IDROID_EXEC_FEATURE_SYSTEM_MODE                                            \
  (IDROID_EXEC_FEATURE_POINTER_AUTHENTICATION | IDROID_EXEC_FEATURE_AMX |          \
   IDROID_EXEC_FEATURE_SYSTEM | IDROID_EXEC_FEATURE_SYSTEM_REGISTERS |             \
   IDROID_EXEC_FEATURE_FULL_SYSTEM)
int idroid_exec_runtime_create_with_features(const char* cache_dir, uint32_t features,
                                             IdroidExecRuntime** out_runtime);
void idroid_exec_runtime_destroy(IdroidExecRuntime* runtime);

// Copy an immutable ARM64 code snapshot into the runtime at guest address base.
int idroid_exec_register_code(IdroidExecRuntime* runtime, uint64_t base,
                              const uint8_t* code, size_t len);
// Register executable code for running only (no extra probe snapshot kept; Stela
// still copies the bytes once into its owned immutable CodeRegion).
int idroid_exec_register_code_runtime(IdroidExecRuntime* runtime, uint64_t base,
                                      const uint8_t* code, size_t len);

#if defined(IDROID_X86_TRANSLATOR)
// Diagnose a host address inside translated code: looks up the loaded block
// and recovery row covering it (diagnostic only; executes and changes nothing).
// Returns IDROID_EXEC_OK with out_site->found = 0 when no loaded block owns it.
int idroid_exec_diagnose_host_fault(IdroidExecRuntime* runtime, uint64_t host_address,
                                    IdroidExecFaultSite* out_site);
#endif

// Map a guest memory region at its exact native address. initial_bytes may be
// NULL when initial_bytes_len is zero; rwx_flags uses IDROID_EXEC_MEM_*.
int idroid_exec_map_memory(IdroidExecRuntime* runtime, uint64_t guest_address,
                           uint64_t size, const uint8_t* initial_bytes,
                           size_t initial_bytes_len, uint32_t rwx_flags);

int idroid_exec_thread_create(IdroidExecThread** out_thread);
void idroid_exec_thread_destroy(IdroidExecThread* thread);

// General purpose registers x0..x30.
int idroid_exec_set_x(IdroidExecThread* thread, uint32_t reg, uint64_t value);
int idroid_exec_get_x(const IdroidExecThread* thread, uint32_t reg, uint64_t* out_value);
// Pointer to the thread's contiguous x0..x30 array (for guest::gpr_ptr on x86_64).
int idroid_exec_gpr_ptr(IdroidExecThread* thread, uint64_t** out_value);
// Bind the calling host thread's translated guest thread for guest_ctx.h accessors.
void idroid_exec_bind_thread(IdroidExecThread* thread);
int idroid_exec_set_sp(IdroidExecThread* thread, uint64_t value);
int idroid_exec_get_sp(const IdroidExecThread* thread, uint64_t* out_value);
int idroid_exec_set_pc(IdroidExecThread* thread, uint64_t value);
int idroid_exec_get_pc(const IdroidExecThread* thread, uint64_t* out_value);
int idroid_exec_set_nzcv(IdroidExecThread* thread, uint32_t value);
int idroid_exec_get_nzcv(const IdroidExecThread* thread, uint32_t* out_value);

// Vector registers v0..v31 (128 bits, low 64 bits first).
int idroid_exec_set_v(IdroidExecThread* thread, uint32_t reg, uint64_t low, uint64_t high);
int idroid_exec_get_v(const IdroidExecThread* thread, uint32_t reg,
                      uint64_t* out_low, uint64_t* out_high);
#if defined(__x86_64__)
// Floating-point status and control registers (FPSR/FPCR) of the translated thread.
int idroid_exec_set_fpsr(IdroidExecThread* thread, uint32_t value);
int idroid_exec_get_fpsr(const IdroidExecThread* thread, uint32_t* out_value);
int idroid_exec_set_fpcr(IdroidExecThread* thread, uint32_t value);
int idroid_exec_get_fpcr(const IdroidExecThread* thread, uint32_t* out_value);
#endif

// Run translated code until stop_pc (when has_stop_pc is nonzero), a
// synchronous trap (svc/brk), the block budget or another runtime stop.
// The stop report gives the reason, trap immediate and trapping PC.
int idroid_exec_run(IdroidExecRuntime* runtime, IdroidExecThread* thread,
                    int has_stop_pc, uint64_t stop_pc, uint64_t block_budget,
                    IdroidExecStop* out_stop);

// Same run contract as idroid_exec_run, but enters Stela's
// BlockRuntime::run_with_system with the shim's host-side Dispatcher for
// System-class exits (system registers, barriers, maintenance). The runtime
// must have Features::SYSTEM; unknown system registers stop with
// IDROID_EXEC_STOP_SYSTEM and a message in idroid_exec_last_error().
int idroid_exec_run_with_system(IdroidExecRuntime* runtime, IdroidExecThread* thread,
                                int has_stop_pc, uint64_t stop_pc, uint64_t block_budget,
                                IdroidExecStop* out_stop);

// Create a software PAuth context for address_space from eight caller-supplied
// u64 fixed key words: IA_lo, IA_hi, IB_lo, IB_hi, DA_lo, DA_hi, DB_lo, DB_hi.
// The shim never substitutes host randomness for missing keys.
int idroid_exec_pauth_context_create(uint64_t address_space, const uint64_t* key_words,
                                     IdroidExecPauthContext** out_context);
// Create a PAuth context with the address-authentication keys disabled: the
// translated backend models the native keys-off/no-PAuth emulation (PAC/AUT
// are no-ops; authenticated branches, returns and loads are plain forms).
int idroid_exec_pauth_context_create_disabled(uint64_t address_space,
                                              IdroidExecPauthContext** out_context);
#if defined(__x86_64__)
// Same as idroid_exec_pauth_context_create_disabled, but also supplies the
// software PACGA (generic) key from two caller-supplied u64 words (KeyLo,
// KeyHi). The shim does not invent the key; the caller chooses it as the
// native backend generates its own generic key in kernel/isa_compat.cpp.
int idroid_exec_pauth_context_create_disabled_with_generic_key(
    uint64_t address_space, const uint64_t* generic_key_words,
    IdroidExecPauthContext** out_context);
#endif
void idroid_exec_pauth_context_destroy(IdroidExecPauthContext* context);

// Same run contract as idroid_exec_run_with_system, but also supplies the
// software PAuth context; requires Features::SYSTEM and
// Features::POINTER_AUTHENTICATION (for example IDROID_EXEC_FEATURE_SYSTEM_MODE).
// PA helper exits are completed by pauth_context, System exits by the dispatcher.
int idroid_exec_run_with_system_and_pauth(IdroidExecRuntime* runtime,
                                          IdroidExecThread* thread,
                                          const IdroidExecPauthContext* pauth_context,
                                          int has_stop_pc, uint64_t stop_pc,
                                          uint64_t block_budget, IdroidExecStop* out_stop);

// Result of translating one basic block from registered code without executing it.
// On success source_bytes is the consumed extent and successors are the block's
// static successor PCs. On failure source_bytes is zero and error_pc/error_word
// identify the failing instruction when available.
typedef struct IdroidExecBlockInfo {
  uint64_t source_bytes;
  uint64_t error_pc;
  uint32_t error_word;
  uint32_t has_error_word;
  uint32_t successor_count;
  // Nonzero when the translated block ends in a System-class host-callback
  // exit (Stela ExitKind::System, value 11) whose terminal instruction is a
  // system-register/maintenance/trap operation rather than inline code.
  uint32_t system_exit;
  uint64_t successors[16];
} IdroidExecBlockInfo;

int idroid_exec_translate_block(IdroidExecRuntime* runtime, uint64_t pc,
                                IdroidExecBlockInfo* out_info);

// Last error message on this thread; valid until the next shim call.
const char* idroid_exec_last_error(void);
// Error text with per-instruction addresses/encodings normalized, for grouping.
const char* idroid_exec_last_error_group(void);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
// Runs the x86_64 translator self-test when argv contains --exec-selftest.
// Returns -1 when the flag is absent, 0 when all cases passed, 1 otherwise.
// Weak so IDROID_X86_TRANSLATOR=OFF builds link without the translator file.
#if defined(__GNUC__)
int idroid_exec_selftest_main(int argc, char** argv) __attribute__((weak));
#else
int idroid_exec_selftest_main(int argc, char** argv);
#endif
#endif

#endif  // IDROID_EXEC_H
