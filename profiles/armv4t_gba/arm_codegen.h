// arm_codegen.h — IR → C code emission.
//
// Lowers each decoded `Instr` to a sequence of C statements that
// operate on the recomp ABI (g_cpu / bus_read_* / bus_write_* /
// arm_shift_* / arm_set_* / runtime_dispatch — see runtime_arm.h).
//
// The output is meant to be dropped directly into a `void fname(void)`
// body emitted by tools/gba_recompile/main.cpp. Each call to
// emit_instr returns a block of C source that:
//   - wraps in `if (arm_cond_passes(...))` for non-AL conditions,
//   - reads operands from g_cpu (with PC = pc+8 / pc+4 baked in
//     statically when R15 is read in operand position),
//   - writes results to g_cpu and (when the instruction writes PC)
//     emits a trailing `return;` so the runtime exec loop re-enters
//     runtime_dispatch with the new PC.
//
// PRINCIPLES.md "Interpreter is informative, never load-bearing":
// the interpreter is the semantic reference but is NEVER called from
// generated code. If emit_instr can't lower an op yet it returns
// `not_implemented = true` and the caller emits a
// `runtime_unimplemented_op(...)` abort — never an interpreter
// fallback.

#pragma once

// Consumers can retain the old emission API until this capability is present.
#define ARMV4T_GBA_HAS_GUEST_INSTRUCTION_ACCOUNTING 1
#define ARMV4T_GBA_HAS_RUN_INSTRUCTION_ACCOUNTING 1

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "arm_ir.h"

namespace armv4t {

struct CodegenResult {
    std::string text;          // emitted C source for the block
    bool not_implemented;      // true if at least one Instr fell through
    std::size_t emitted_count;
};

// Context passed to per-instruction emission. The function-name map
// lets direct B/BL targets lower to a C function call when the
// target is known to be a recompiled function in the same dispatch
// table; unknown targets fall back to runtime_dispatch.
struct CodegenCtx {
    // Key is (addr << 1) | thumb_bit. Direct B/BL preserves the
    // current instruction-set state, so codegen can resolve the
    // correct same-mode callee even when ARM and THUMB entries share
    // the same numeric address.
    const std::unordered_map<uint64_t, std::string>* names_by_key = nullptr;
    uint32_t current_function_addr = 0xFFFFFFFFu;
    uint32_t current_function_end_addr = 0xFFFFFFFFu;
    bool current_function_thumb = false;
    bool force_bx_c_return = false;

    // Optional guest placement of a byte-verified code template's canonical
    // entry. The caller captures this expression in a local uint32_t. Canonical
    // and live addresses must share a bus class: RAM (EWRAM/IWRAM), or cartridge
    // ROM (0x08..0x0D). Fetch waits use the live region; cartridge prefetch uses
    // the live PC. PC operands and resume state use
    // this base plus their canonical offset; literal data immediates do not.
    // Empty preserves ordinary fixed-address code generation byte-for-byte.
    std::string runtime_pc_base;

    // A guarded native template may treat the imm12 field of an AL, non-S
    // MOV/ADD (no PC operands/destination) as live data. The operation and
    // registers remain fixed and validated; no instruction is decoded at run
    // time. Requires runtime_pc_base and supports_runtime_arm_immediate().
    bool runtime_arm_immediate = false;

    // Stage 2 idle-loop elision. Set of back-edge branch PCs whose
    // in-function backward branch closes a statically-eligible
    // quiescent loop (no stores / calls / SWI / mode-change / PC-write
    // in the body — only DP/MOV, loads, MUL, MRS, and this single
    // conditional back-edge). For those branches emit_direct_branch
    // emits a runtime_idle_backedge() probe before the `goto` so the
    // runtime can dynamically prove the loop idle and fast-forward the
    // scheduler to the next event boundary. nullptr → no elision.
    // Populated per-function by emit_function.cpp's pre-scan.
    const std::unordered_set<uint32_t>* idle_backedge_pcs = nullptr;

    // Exact instruction PCs whose decoded THUMB data-processing immediate is
    // allowed to consult runtime_thumb_alu_immediate(). nullptr/empty keeps
    // the original compile-time literal, so games that do not explicitly opt
    // in pay no generated-code branch or callback cost.
    const std::unordered_set<uint32_t>* alu_immediate_override_pcs = nullptr;
    // With runtime_pc_base these remain exact live guest PCs; generated guards
    // prevent even an accepting callback from affecting other placements.

    // Far-branch BLs: instruction PC (the THUMB BL suffix, or the ARM BL) →
    // static target, for BLs whose link value the caller's analysis proved
    // dead at the target. They still write LR architecturally but lower like
    // B: no call-return frame is pushed, because no guest return can ever
    // consume it. nullptr/absent → every BL is a call.
    const std::unordered_map<uint32_t, uint32_t>* link_branch_targets = nullptr;

    // In-body goto targets: instruction addresses inside
    // [current_function_addr, current_function_end_addr) that carry a C label
    // in the emitted body (backward branch targets + mid-function
    // alias/resume entries, including branch-target blocks rolled in from the
    // walk-end gap by the finder). A direct branch to one of these lowers to
    // `goto L_<addr>` instead of a C call, keeping split loops inside a single
    // host frame. nullptr → forward in-body branches lower to calls as before.
    const std::unordered_set<uint32_t>* in_body_goto_targets = nullptr;

    // A bounded local-CPU/RAM block, with prefix settlement on device access.
    bool native_region = false;

    // Block CPU timing (the HLE CPU contract). Instead of an out-of-line
    // runtime_should_yield() before and runtime_tick() after every
    // instruction, cycles accumulate in the function-local `_blk` (declared by
    // the caller at function entry, see block_timing_prologue()) and are
    // charged once per block: at block leaders, which also run the yield
    // check, and folded into the tick every control transfer already makes.
    // Non-leader instructions test one global word (g_runtime_slow_path) and
    // take the boundary only when an observer, a device store, a mode change
    // or a debugger needs instruction granularity. Time stays deterministic
    // for a build; devices, IRQ delivery and yields land at block boundaries.
    // false (default) is the exact per-instruction LLE emission, byte for byte.
    bool block_timing = false;
    // Set by the caller for the instruction that starts a block in
    // block_timing mode: span starts, in-body goto targets and resume aliases.
    bool block_leader = false;
};

// Function-entry declaration required by block_timing bodies.
inline const char* block_timing_prologue() { return "    uint32_t _blk = 0u;\n"; }
// Charge a block's pending cycles before leaving through a path that does not
// tick (function fall-through dispatch).
inline const char* block_timing_flush() { return "    if (_blk) { runtime_tick(_blk); _blk = 0u; }\n"; }

class ArmCodegen {
public:
    static bool supports_native_region(const Instr&);
    static bool supports_runtime_arm_immediate(const Instr& i) {
        return !i.thumb && !i.is_undefined && i.cond == Cond::AL &&
            !i.set_flags && i.rd < 15 && i.op2.kind == Op2::Kind::Imm &&
            (i.op == IrOp::MOV || (i.op == IrOp::ADD && i.rn < 15));
    }

    // Emit C source for one decoded instruction. `not_implemented`
    // is set true if the IR shape is not yet lowered. The string
    // ends in a newline; callers may indent it as they please.
    static std::string emit_instr(const Instr& i, const CodegenCtx& ctx,
                                  bool* not_implemented);

    // Optional consumer-owned guest instruction accounting. The expression
    // must be a side-effect-free uint64_t lvalue. Generated code increments
    // it inline once after pre-execution yield checks, including condition-
    // failed fetches. The consumer's RAM guards must precede this source.
    // Undefined/unimplemented rejection is not an executed instruction; an
    // unsupported conditional op still counts if its condition fails.
    // Empty preserves existing output and requires no runtime ABI symbol.
    // Native-region bodies do not increment it: the consumer must settle
    // the region's accepted instruction count once. Counter storage and any
    // snapshot/discard of speculative execution remain consumer-owned and
    // must not become guest CPU/save/netplay state or HLE-equivalent work.
    static std::string emit_instr(const Instr& i, const CodegenCtx& ctx,
                                  bool* not_implemented,
                                  const std::string& guest_instruction_counter);

    // Batched accounting: add the run length once at its entry, then supply
    // the static suffix length (including this instruction) to this overload.
    // It emits no ordinary per-instruction counter update. Pre-execution
    // yields and rejected instructions refund that unexecuted suffix.
    // Zero remaining retains the single-instruction overload's behaviour.
    // A control transfer must be last; actual control targets start new runs.
    // An additional alias/resume/fallback entry charges only its suffix, while
    // normal fall-through must skip that entry charge. External guards refund
    // the suffix before leaving, including the current instruction.
    // Run mode replaces existing yield/boundary/tick calls with the accounted
    // runtime_instruction_run_* C ABI. Those wrappers refund on exceptions;
    // normal true yields are refunded here. Other unwinding callbacks must
    // settle the pending run or make accounting unavailable.
    static std::string emit_instr(const Instr& i, const CodegenCtx& ctx,
                                  bool* not_implemented,
                                  const std::string& guest_instruction_counter,
                                  uint32_t remaining_including_current);
    static bool instruction_run_ends_after(const Instr& i);
    static std::string emit_instruction_run_begin(const std::string& counter,
                                                  uint32_t count);
    static std::string emit_instruction_run_refund(const std::string& counter,
                                                   uint32_t remaining);

    // Block-level helper: invoke emit_instr on every entry,
    // concatenate the result, and report whether any instruction
    // fell through.
    static CodegenResult emit_block(const std::vector<Instr>& block,
                                    const CodegenCtx& ctx);
    static CodegenResult emit_block(const std::vector<Instr>& block,
                                    const CodegenCtx& ctx,
                                    const std::string& guest_instruction_counter);
};

}  // namespace armv4t
