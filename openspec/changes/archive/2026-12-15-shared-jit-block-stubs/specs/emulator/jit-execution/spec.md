# jit-execution Specification Delta

## ADDED Requirements

### Requirement: Compiled blocks share dispatch and frame scaffolding

Compiled blocks SHALL emit their guest-instruction bodies and slow-access
stubs while sharing one process-wide JIT prologue, return epilogue, and chain
resolver. A block root entry SHALL be a trampoline that preserves the caller's
callee-saved block register, installs the block pointer, and enters the shared
prologue; chained blocks SHALL enter the block body with the existing root
frame. The shared return epilogue SHALL restore the caller's saved registers
and return the consumed cycle delta. Shared dispatch SHALL preserve the existing
deadline, pending-interrupt, observation, `no_chain`, mapping-generation, and C
resolver behavior.

#### Scenario: Root entry and return

- **WHEN** the scheduled runner enters a compiled block through its root entry
- **THEN** the shared prologue sets up the pinned CPU, bus, cycle, deadline, and
  guest-window registers, executes the block body, and the shared return
  epilogue restores the caller's registers and returns the cycle delta

#### Scenario: Chained successor

- **WHEN** a block tail chains to an already compiled successor
- **THEN** control reaches the successor body directly using the existing root
  frame, and the shared chain resolver handles deadline, interrupt, `no_chain`,
  or resolver fallback cases

#### Scenario: Shared prologue memory base

- **WHEN** a machine has a guest window or uses the arena-backed no-window path
- **THEN** the shared prologue selects `fastmem_base` when present and `ram`
  otherwise without changing guest memory results or cycles

#### Scenario: Windows and System V register restoration

- **WHEN** a compiled block returns to its host caller on either supported
  platform
- **THEN** all callee-saved registers including the register used to carry the
  block pointer are restored and the host stack is balanced
