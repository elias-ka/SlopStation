# emulator/jit-execution Specification

## Purpose

Defines the optional host-code execution tier for cached R3000 blocks: when a
block may be translated, what state and cycle behavior it must preserve, how
compiled code is invalidated, and how the interpreter remains the fallback.

## Requirements

### Requirement: JIT blocks preserve cached-block semantics

Executing a JIT-translated block SHALL produce the same architectural state and
consume the same cycles as executing its cached block through the block
interpreter, including delay slots, pending loads, exceptions, multiply and
divide stalls, and GTE command latency.

#### Scenario: Straight-line block

- **WHEN** a RAM block of independent integer instructions is JIT-executed
- **THEN** the general registers, HI/LO, program counters, and consumed cycles match block-interpreter execution

#### Scenario: Load delay

- **WHEN** a JIT block contains a load whose successor reads the loaded register
- **THEN** the successor observes the value from before the load and the load commits according to the block's load mode

#### Scenario: Exception

- **WHEN** a JIT block takes a load, store, overflow, syscall, break, or coprocessor-unusable exception
- **THEN** the block stops, EPC and BADVADDR match single-step execution, and execution resumes at the exception vector

#### Scenario: Multiply, divide, and GTE latency

- **WHEN** a JIT block executes a multiply, divide, or GTE command
- **THEN** HI/LO, the GTE state, and the reported cycles match block-interpreter execution

### Requirement: JIT executes only eligible cached blocks

The JIT SHALL execute only blocks built from main RAM or read-only BIOS ROM that
contain no observation PC and no unresolved load-delay state at the block
boundary. Main-RAM blocks in the first 64 KiB of physical RAM SHALL revalidate
their instruction words before entry and SHALL not be entered through the
unvalidated chain fast path. Every fetch from the scratchpad, I/O, or another
non-cacheable region SHALL use the existing single-step or block-interpreter
path. An eligible block SHALL be compiled on first entry when a JIT backend is
available.

#### Scenario: Eligible RAM block

- **WHEN** the next block was built from main RAM and contains no observation PC or boundary pending load
- **THEN** the JIT compiles and executes it on first entry

#### Scenario: Eligible BIOS ROM block

- **WHEN** the next block was built from read-only BIOS ROM and contains no observation PC or boundary pending load
- **THEN** the JIT compiles and executes it on first entry and the block charges the fetch cost of the BIOS address it was built from

#### Scenario: Low RAM block revalidation

- **WHEN** a low-RAM block is looked up after its words changed without a guest flush
- **THEN** the stale cached block is rebuilt and its compiled code is retired before execution

#### Scenario: Non-RAM fetch

- **WHEN** the next instruction is fetched from the scratchpad, I/O, or a region that is neither main RAM nor BIOS ROM
- **THEN** the existing single-step or block-interpreter path executes it and no JIT block is entered

#### Scenario: Observation PC

- **WHEN** the next instruction is a registered observation PC
- **THEN** the scheduled run stops before executing it and the JIT is not entered

#### Scenario: Delay-slot entry or debug run

- **WHEN** execution starts in a branch delay slot or a debug client is attached
- **THEN** the precise single-step path executes and the JIT is inactive

### Requirement: JIT code is scoped to its block generation

Compiled code SHALL remain valid only while its cached block's instruction words
and bus mapping generation match the memory it was built from. A guest flush,
mapping change, reset, host program load, or debugger write SHALL prevent
stale compiled code from executing. A guest flush or other code-generation
change SHALL retire only the blocks whose instruction words no longer match;
unchanged compiled blocks SHALL retain their code and patched callsites. A
mapping change SHALL retire every compiled block.

#### Scenario: Guest flush after writing code

- **WHEN** software writes new instructions to RAM and then writes the cache-control register
- **THEN** no compiled code built from the old words executes

#### Scenario: Unchanged blocks survive a code-generation change

- **WHEN** a guest flush or host code-generation change leaves a compiled block's instruction words unchanged
- **THEN** that block keeps its compiled code and patched callsites while blocks whose words changed are retired

#### Scenario: Mapping change

- **WHEN** a RAM or BIOS mirror mapping changes
- **THEN** compiled code built under the old mapping is not entered and every compiled block is discarded

#### Scenario: Reset or host program load

- **WHEN** the machine resets or the host copies a PS-EXE into RAM
- **THEN** no previously compiled block is reused for the changed memory

#### Scenario: Debugger write

- **WHEN** the debugger writes new instructions to RAM while attached and scheduled execution later resumes
- **THEN** no compiled block built from the pre-write words executes

#### Scenario: Compilation failure

- **WHEN** code generation or executable-memory allocation fails for a block
- **THEN** that block remains on the block-interpreter path and execution continues

#### Scenario: Mapping change at a block boundary

- **WHEN** the bus mapping generation has changed since a compiled block was built
- **THEN** the successor is resolved through the scheduled runner instead of entering compiled code whose direct accesses were baked under the old mapping

### Requirement: JIT preserves observation and device boundaries

A JIT block SHALL stop before an observation PC, after a device-register or
cache-flush store, and after an exception, and SHALL check for interrupts at
block entry. Device effects SHALL be visible before the next block executes.

#### Scenario: Device-register store

- **WHEN** an instruction inside a JIT block stores to a device register
- **THEN** the block ends after that store and the machine services the device effect before the next block

#### Scenario: Cache-flush store

- **WHEN** an instruction inside a JIT block writes the cache-control register
- **THEN** the block ends after that instruction and the next instruction is fetched from the new mapping

#### Scenario: Interrupt at block entry

- **WHEN** an interrupt is pending before a JIT block starts
- **THEN** the interrupt exception is taken with EPC identifying the block's first instruction and the block is not entered

### Requirement: JIT execution is optional and fail-safe

JIT execution SHALL be optional at build and run time. A block whose
compilation has not succeeded or is ineligible MAY remain in the block
interpreter, a failed compilation or unavailable executable memory SHALL fall
back to it, and disabling the JIT SHALL preserve guest behavior.

#### Scenario: Cold block

- **WHEN** a block is not compiled because its compilation is unavailable or failed
- **THEN** the block interpreter executes it and execution continues

#### Scenario: JIT disabled at run time

- **WHEN** the JIT is disabled by the runtime switch
- **THEN** the scheduled path behaves as the existing block interpreter and all suites pass

#### Scenario: JIT disabled at build time

- **WHEN** the project is built without the JIT option
- **THEN** the emulator builds and runs without executable-memory or code-generation dependencies

#### Scenario: Executable memory unavailable

- **WHEN** the host cannot provide executable memory
- **THEN** the machine continues on the block-interpreter path and reports no JIT failure to the guest

### Requirement: Differential mode verifies JIT against the interpreter

A differential mode SHALL execute the same cached block through the JIT and the
block interpreter from identical CPU and bus snapshots and SHALL compare
architectural state and consumed cycles. A divergence SHALL be reported as a
test failure.

#### Scenario: Matching block

- **WHEN** a block is executed through both backends from the same snapshot
- **THEN** registers, COP0, HI/LO, pending loads, program counters, and cycles match

#### Scenario: Divergent block

- **WHEN** a translated block produces different state or cycles from the block interpreter
- **THEN** the differential run reports the block address and the differing state and fails the test

### Requirement: Benchmark reports JIT throughput

The headless benchmark SHALL report JIT throughput for the documented workload
alongside the precise and block-interpreter paths, including emulated cycles,
wall seconds, and cycles per second.

#### Scenario: JIT benchmark run

- **WHEN** the benchmark runs the documented workload through the JIT path
- **THEN** it reports emulated cycles, wall seconds, and the resulting rate

#### Scenario: Comparison

- **WHEN** the benchmark runs more than one path
- **THEN** it reports each path's rate and the ratio to the precise path

### Requirement: JIT chains compiled blocks without a runner round trip

While a scheduled run has no device deadline, observation PC, interrupt, or
budget boundary pending, the JIT SHALL resolve a compiled RAM or BIOS successor
from the code cache and enter it directly. When the successor is eligible but
not compiled yet, the chain resolver SHALL compile it and enter its chain entry
directly instead of returning to the scheduled runner. A non-cacheable
successor, an observation PC, a pending interrupt, or a pending boundary SHALL
still return to the scheduled runner and use the existing resolver. A cached
successor whose tag, mapping, or generation no longer matches SHALL fall back
to the resolver instead of executing stale code.

#### Scenario: Hot loop

- **WHEN** a compiled block's successor is another compiled RAM or BIOS block and no boundary is due
- **THEN** control transfers directly to the successor without a return to the scheduled runner

#### Scenario: Deadline reached

- **WHEN** the cycle budget for the scheduled run is exhausted at a block boundary
- **THEN** the JIT stops at the boundary and reports the consumed cycles

#### Scenario: Observation PC

- **WHEN** the next block would start at a registered observation PC
- **THEN** no compiled successor is entered and the scheduled runner observes the PC

#### Scenario: Uncompiled successor

- **WHEN** the successor block is eligible for compilation but has no compiled chain entry yet
- **THEN** the chain resolver compiles it and enters its compiled entry without returning to the scheduled runner

#### Scenario: Interrupt pending

- **WHEN** an interrupt is pending at a block boundary
- **THEN** control returns to the runner so the exception is taken before the successor executes

#### Scenario: Stale predicted successor

- **WHEN** a block's predicted successor no longer matches the next guest pc or its generation
- **THEN** the JIT resolves the successor again and does not execute the stale block

### Requirement: JIT mid-block stops preserve interpreter pc state

A JIT block that stops after a device-register store, a cache-flush store, or an
exception SHALL leave `pc`, `next_pc`, `current_pc`, `in_delay_slot`,
`delay_next`, and the exception flag equal to block-interpreter execution of the
same instructions.

#### Scenario: Device store in a straight-line block
- **WHEN** an instruction inside a JIT block stores to a device register
- **THEN** the block stops after the store with `pc` addressing the next instruction and the device effect already applied

#### Scenario: Device store in a delay slot
- **WHEN** a store in a branch delay slot reaches a device register
- **THEN** the block stops with `pc` set to the branch target or fall-through exactly as the block interpreter leaves it

#### Scenario: Faulting access
- **WHEN** a generated load or store faults
- **THEN** the block stops with the exception state and program counters matching block-interpreter execution

#### Scenario: Branch fall-through
- **WHEN** a JIT block ends with a not-taken conditional branch and its delay slot
- **THEN** the successor pc is the instruction after the delay slot, matching block-interpreter execution

### Requirement: JIT hot-path throughput floor

On the reference machine, the documented ALU workload executed through the JIT
path SHALL reach at least 350 million emulated cycles per second, measured with
the headless benchmark in a Release build. The documented game workload SHALL
reach at least 1.15x the pre-change execution-core throughput recorded in the
change design, counting JIT, block-interpreter, and precise cycles together.

#### Scenario: Reference ALU workload

- **WHEN** the benchmark runs the documented ALU workload through the JIT path
- **THEN** the reported rate is at least 350 million emulated cycles per second

#### Scenario: Game CPU throughput

- **WHEN** the benchmark runs the documented game workload with execution-tier attribution enabled
- **THEN** the reported execution-core cycles per wall second are at least 1.15x the pre-change baseline

#### Scenario: Differential suites still pass

- **WHEN** the JIT state bookkeeping, register cache, or chaining changes
- **THEN** the JIT differential tests, the CPU conformance suites, and the game benchmark all complete without a state divergence

### Requirement: JIT compilation storage is reclaimed

Executable spans allocated for compiled blocks SHALL be released when their
block is evicted from the code cache or their machine is destroyed. A long run
with repeated block evictions SHALL NOT permanently lose JIT compilation
because dead spans accumulated.

#### Scenario: Eviction reclaims spans

- **WHEN** cached blocks are repeatedly built, compiled, and evicted during a run
- **THEN** spans belonging to evicted blocks are released and later blocks can still be compiled without a full flush

#### Scenario: Machine destruction releases spans

- **WHEN** a machine with compiled blocks is destroyed
- **THEN** its executable spans are released and a later machine can compile blocks again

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

### Requirement: Dynamic fastmem accesses share one slow stub

Each dynamic fastmem load or store SHALL emit one out-of-line slow-memory stub
per access. Both a width-alignment failure branch and a patched fault-handler
jump slot SHALL target that single stub. The slow stub SHALL spill the
pre-access register cache, complete the access through the checked helper,
preserve exact cycles and architectural state, and return through the shared
block epilogue.

#### Scenario: Misaligned access uses the slow stub

- **WHEN** a generated dynamic fastmem access is misaligned for its width
- **THEN** it branches to the out-of-line slow stub, raises the documented
  address exception, and matches block-interpreter state and cycles

#### Scenario: Fault handler patches to the slow stub

- **WHEN** a generated dynamic fastmem access faults through the guest window
- **THEN** the fault handler patches the access slot to the same slow stub and
  the access completes exactly once with the checked bus behavior

#### Scenario: Load commit keeps the pre-access cache snapshot

- **WHEN** a dynamic fastmem load result commits into the block register cache
- **THEN** the slow stub still has the pre-access cached guest-register values
  to spill if the load takes the slow path

#### Scenario: Load data cost branch

- **WHEN** a dynamic fastmem load completes through the window
- **THEN** RAM and BIOS data costs converge at the load commit point and match
  the checked path's cycle accounting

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
