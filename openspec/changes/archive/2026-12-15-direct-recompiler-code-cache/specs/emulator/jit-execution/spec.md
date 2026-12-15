# jit-execution Specification Delta

## MODIFIED Requirements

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
