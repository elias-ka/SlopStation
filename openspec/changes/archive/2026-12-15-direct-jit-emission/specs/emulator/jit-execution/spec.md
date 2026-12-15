# jit-execution Specification Delta

## ADDED Requirements

### Requirement: JIT emits host code through a direct persistent encoder

The JIT SHALL encode supported x86-64 instruction forms directly into a
reusable flat byte buffer with local label/fixup resolution, then allocate the
executable span and copy the finalized bytes into it. Block compilation and
shared stubs SHALL NOT use a per-block assembler CodeHolder, flatten, or
relocation pass. Unsupported operand forms or encoder capacity exhaustion SHALL
fail compilation cleanly so the block interpreter remains the fallback.

#### Scenario: Direct block encoding

- **WHEN** a block is compiled
- **THEN** its host instructions and labels are written directly into the
  reusable byte buffer, fixups are resolved, and the finalized bytes are copied
  into an executable span without an assembler relocation pass

#### Scenario: Shared stub encoding

- **WHEN** the shared root, return, or chain-dispatch stubs are built
- **THEN** they are emitted through the same direct encoder and published as
  process-lifetime executable bytes

#### Scenario: Encoder failure falls back

- **WHEN** a block exceeds encoder capacity or a label/fixup cannot be resolved
- **THEN** compilation fails and the scheduled runner uses the block interpreter

### Requirement: JIT decodes guest instruction words at compile time

`jit_compile` SHALL decode a block's raw instruction words into a
compiler-local op buffer and SHALL NOT emit host code from the persistent
decoded `CachedBlock::ops` array. Delay-slot, side-exit, and load-delay
specialization metadata SHALL be reconstructed from the words and block shape
with the same semantics as the block builder. The resulting host code SHALL
preserve the same architectural state and cycles as block-interpreter
execution.

#### Scenario: Compiler-local decode matches cached semantics

- **WHEN** a block built from RAM or BIOS words is compiled
- **THEN** its compiler-local decoded operations and generated host code match
  the block-interpreter state, cycles, load modes, and delay-slot behavior

#### Scenario: Branch delay and trace side exits

- **WHEN** a block ends in a branch or contains trace side exits
- **THEN** decoding raw words reconstructs delay-slot placement and side-exit
  targets before host code is emitted

#### Scenario: Fastmem and slow-path accesses

- **WHEN** a compiled block containing RAM, BIOS, device, scratchpad, or
  unmapped accesses executes
- **THEN** direct fastmem encoding and checked slow paths preserve the existing
  value, cycle, exception, and patch behavior
