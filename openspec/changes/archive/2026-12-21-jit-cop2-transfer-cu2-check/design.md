# Design

## Context

`emit_memory` emits inline Lwc2/Swc2 accesses in all three memory paths
(constant-address fastmem, patched fastmem, and software fallback). The COP2
register/command ops already guard with `emit_cop2_cold_check`, but the transfer
instructions did not. The slow/fault path already reaches `op_lwc2`/`op_swc2`,
which check `cop_enabled(cpu, 2)` and call `take_exception(cpu, EXC_CPU, 0, 2)`.

## Decision

At the top of `emit_memory`, for Lwc2 and Swc2 emit the same `SR.CU2` test and
branch to a `JitColdExit` as `emit_cop2_cold_check`. The cold exit runs through
`cpu_jit_step_op`, preserving delay-slot/current-PC bookkeeping, and raises
EXC_CPU with CE=2 before any address or GTE access. Enabled CU2 falls through to
the existing inline memory path unchanged. A JIT-on CTest run of the CPU
manifest covers the regression in CI.
