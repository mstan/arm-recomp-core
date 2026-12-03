# arm-recomp-core

Current licensing and the grant for existing owner contributions are documented in [LICENSE-SCOPE.md](LICENSE-SCOPE.md).

Shared ARM recompiler architecture core used by ARM-based recompilation
projects.

`include/arm_recomp/alu.hpp` provides inline C++17 arithmetic, condition,
shift/rotate and sign-extension primitives. The existing common and GBA
profiles use this same implementation. Direct consumers may keep their own
instruction descriptors, profile exclusions, state layouts and carry-action
encodings while using the primitives without runtime dispatch or state copies.
Condition evaluation retains lazy flag access for packed state views.
Instruction operand helpers additionally preserve the carry-update action,
encoded immediate count policy and low-byte register count policy. Their carry
getter observes caller state only for RRX; full-width primitive shifts remain
available for callers with that wider contract.

This repository is a source package, not a standalone runtime. Consumers own
their platform runtime ABI, memory map, generated dispatch tables, scheduler,
and device models. The shared core owns architecture-facing pieces such as ARM
and Thumb decode, normalized IR, the reference interpreter, shared CPU state
types, and profile-specific code generation.

## Consumers

Public repositories that pin this core as a submodule today:

- [ndsrecomp](https://github.com/RetroPortingToolKit/ndsrecomp) — Nintendo DS
- [gbarecomp](https://github.com/mstan/gbarecomp) — Game Boy Advance
- [wiillr](https://github.com/mstan/wiillr) — Nintendo Wii

The repository boundary mirrors the `m68k-recomp-core` pattern used by the
68k-based recompilers: architecture code lives here, while each consumer keeps
its system-specific runtime, generated-bank registration, device model, and
release packaging.

## CMake

Consumers include `cmake/ArmRecompCore.cmake` and request sources/include paths:

```cmake
set(ARM_RECOMP_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/arm-recomp-core")
include("${ARM_RECOMP_CORE_DIR}/cmake/ArmRecompCore.cmake")
arm_recomp_core_sources(ARM_RECOMP_CORE_SOURCES armv5te_nds)
arm_recomp_core_include_dirs(ARM_RECOMP_CORE_INCLUDE_DIRS armv5te_nds)
```

Profiles:

- `armv4t`: common decode/IR/interpreter sources.
- `armv4t_gba`: GBA ARM7TDMI decode/IR/interpreter sources plus the GBA
  codegen profile.
- `armv5te_nds`: common sources plus the current NDS ARMv5TE codegen profile.

Runtime ABIs remain consumer-owned. NDS keeps `runtime_arm.h`, dual-CPU
dispatch, CP15, live overlays, and bus fast paths in `ndsrecomp`; GBA keeps its
runtime dispatch, symbol registration, overlay shims, and GBA bus/device model
in `gbarecomp`.

## GBA instruction accounting

The `armv4t_gba` emitter has optional instruction-accounting overloads:

```cpp
ArmCodegen::emit_instr(instruction, context, &not_implemented,
                      "g_runtime_compiled_guest_instructions");
```

The final argument names a consumer-owned `uint64_t` lvalue. The emitted code
increments it inline after pre-execution yield checks and before a supported
instruction's condition/body. Condition-failed and NV fetches count once;
undefined or unsupported execution rejected by the emitter does not count.
An unsupported conditional instruction still counts its surviving condition-
failed fetch. Consumer RAM-byte guards must precede the emitted source.

The matching `emit_block` overload forwards the expression per instruction.
These are dynamic executed-instruction counts, distinct from the static
`CodegenResult::emitted_count`. They do not estimate elided idle iterations or
guest instruction equivalents for native service replacements. Native-region
bodies omit the increment; the consumer settles the accepted region count once.
The consumer owns counter storage and discards speculative/shadow counts. These
counters belong outside canonical guest, save and netplay state.

Existing overloads remain unchanged and use an empty expression, preserving
their output without a new runtime symbol. `CodegenCtx` and CPU-state layouts
are unchanged; the common and NDS profiles are unchanged.

### Straight-line run accounting

`ARMV4T_GBA_HAS_RUN_INSTRUCTION_ACCOUNTING` provides plain C emission with
one counter addition per straight-line run. Emit `emit_instruction_run_begin`
with the run length, then use the five-argument `emit_instr` overload with the
number of instructions remaining, including the current one:

```cpp
out += ArmCodegen::emit_instruction_run_begin(counter, 2);
out += ArmCodegen::emit_instr(first, context, &missing, counter, 2);
out += ArmCodegen::emit_instr(last, context, &missing, counter, 1);
```

Ordinary instruction bodies emit no counter update in this form. An early
pre-execution yield or an undefined/unsupported rejection refunds the unexecuted
suffix; condition-failed and NV fetches remain counted. A control transfer must
finish its run (`instruction_run_ends_after`); malformed longer suffixes are
rejected by the emitter.

Consumers split runs at actual control targets and disjoint spans. Additional
alias/resume entries charge only their remaining suffix and enter the existing
body; normal fall-through skips that entry charge. Native-region fallback
entries obey the same rule. Charge before the first external guard, and use
`emit_instruction_run_refund` before a guard leaves without executing the
current instruction. Accepted native regions bypass these charges and settle
once. These rules also apply to exact-timing BIOS bodies and runtime overlays.

Run mode replaces the existing safe-point calls with three consumer C ABI helpers:

- `runtime_instruction_run_should_yield(uint64_t* counter, uint32_t remaining)`
- `runtime_instruction_run_block_boundary(uint32_t pending_cycles, uint64_t* counter, uint32_t remaining)`
- `runtime_instruction_run_tick(uint32_t cycles, uint64_t* counter, uint32_t remaining_after)`

The first two preserve their original truth-value return; tick returns void.
Each host wrapper calls the original operation and, only if it throws, subtracts
its supplied suffix once and rethrows before crossing an overlay boundary. It
leaves the counter untouched on every normal return, including a true yield:
the emitted true-yield path already refunds that suffix. Post-instruction ticks
receive `remaining - 1`; a SWI's pending-cycle preflush receives `remaining`
because the SWI has not executed yet. Terminator-internal ticks have no future
suffix and retain their original calls. No extra safe-point call is emitted.
Other callbacks that can unwind must settle/cancel the pending run or make its
accounting unavailable; the plain C emitter cannot catch arbitrary host exceptions.

No CPU-state layout change is required. Existing runtime calls and generated
output remain unchanged when run mode is off; the older single-instruction
overload remains available.

## Interpreter storage contracts

The common interpreter retains the structured `CPUState` API. An overload
accepts `PackedCpuStateView` over the shared C ABI `ArmCpuState`, using the
same instruction implementation. The view aliases R0-R14 and bank arrays;
PC and modeled CPSR bits are projected until `publish_control()` is called.
Callers must publish at their existing observation boundaries. Bus callbacks
see that published PC/CPSR, while multi-access instructions can expose partial
general-register updates through canonical storage. The view must not outlive
its backing state and cannot be copied or moved.

The packed control projection drops unmodeled CPSR bits, matching the
structured API. This is a caller-selected storage contract, not a new CPU
model, timing model or automatic publication policy. The GBA profile remains
independent.

Configure with `-DARM_RECOMP_CORE_BUILD_TESTS=ON` to run `packed_state_test`
through CTest. It compares both common storage contracts across all Thumb
encodings, deterministic ARM samples, exception banks and bus control/cycle
transcripts. Consumer scheduler/device integration remains a consumer test.

---

<p align="center">
  <sub><b>R.A.I.D. — Retro AI Development</b> · a Discord for AI-assisted retro reverse-engineering, decomp &amp; recomp</sub>
</p>

<p align="center">
  <a href="https://discord.gg/Ad9BwSzctP"><img src=".github/raid-discord.png" alt="Join the Retro AI Development (R.A.I.D.) Discord" width="200"></a>
</p>
