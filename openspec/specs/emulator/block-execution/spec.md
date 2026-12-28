# emulator/block-execution Specification

## Purpose

Executes straight-line instruction blocks decoded from main RAM so repeated code
runs without re-decoding every instruction, while preserving the architectural
effects of one-instruction-at-a-time execution.

## Requirements

### Requirement: Cached blocks preserve architectural state

Executing a cached block SHALL produce the same architectural state and consume
the same cycles as executing its instructions one at a time, including delay
slots, pending loads, exceptions, multiply and divide stalls, and GTE command
latency.

#### Scenario: Straight-line block

- **WHEN** a block of independent integer instructions is executed
- **THEN** the general registers, HI/LO, program counters, and consumed cycles match single-step execution

#### Scenario: Block ends in a branch and delay slot

- **WHEN** a block ends with a branch or jump and its delay slot
- **THEN** the delay slot executes before control transfers and a taken branch also sets the branch-delay exception bit when an exception follows

#### Scenario: Load result waits for its delay slot

- **WHEN** a block contains a load whose immediately following instruction reads the loaded register
- **THEN** the following instruction observes the register value from before the load

#### Scenario: Exception abandons the block

- **WHEN** an instruction in a block takes an exception
- **THEN** the block stops, EPC and BADVADDR match the faulting instruction, and execution resumes at the exception vector

#### Scenario: Multiply and divide latency

- **WHEN** a block executes a multiply or divide followed by a result read
- **THEN** the reported cycles include the same stall as single-step execution

### Requirement: Cached blocks are built only from RAM or BIOS ROM

The cache SHALL hold blocks fetched from main RAM or from read-only BIOS ROM.
Cached blocks in the first 64 KiB of physical main RAM SHALL revalidate their
instruction words against the RAM backing before every entry, because the
kernel patches handlers there without a guest cache flush. Scratchpad, I/O, and
other non-cacheable fetches SHALL use the one-instruction path. RAM and BIOS
fetch costs SHALL follow the address actually used; BIOS blocks SHALL be
invalidated by a mapping change or reset.

#### Scenario: RAM block is cached

- **WHEN** the CPU repeatedly executes a straight-line sequence from main RAM above the first 64 KiB
- **THEN** the sequence is cached and later executions use the cached block

#### Scenario: BIOS fetch uses the single-step path

- **WHEN** a BIOS instruction is fetched before its block is cached or when the block is not eligible for caching
- **THEN** that instruction executes through the one-instruction path

#### Scenario: BIOS ROM block is cached

- **WHEN** the CPU repeatedly executes a straight-line sequence from read-only BIOS ROM
- **THEN** the sequence is cached after the hot threshold and later executions use the cached block with the BIOS fetch cost of its address

#### Scenario: Scratchpad and I/O fetches are not cached

- **WHEN** the CPU fetches from the scratchpad or from I/O space
- **THEN** the fetch follows the existing single-step rules, including any fetch fault

#### Scenario: Low RAM block is cached and revalidated

- **WHEN** the CPU repeatedly executes a straight-line sequence in the first 64 KiB of physical main RAM
- **THEN** the sequence is cached and each entry revalidates its instruction words against the RAM backing, so kernel-patched handlers observe new words on the next entry without a guest flush

#### Scenario: RAM mirror fetch cost

- **WHEN** the same RAM code executes through KUSEG, KSEG0, and KSEG1 addresses
- **THEN** each path charges that address's documented fetch cost

#### Scenario: BIOS mapping change

- **WHEN** the BIOS mirror configuration changes
- **THEN** cached BIOS blocks built under the old mapping are not reused

### Requirement: Cache invalidation follows the guest flush contract

A write to the cache-control register at `FFFE0130h`, a bus mapping change, a
machine reset, a host-side program load, or a debugger write to RAM SHALL
invalidate cached blocks, except that a cache-control flush MAY revalidate a
block in place when its instruction words and bus mapping are unchanged.
Writes to RAM above the first 64 KiB alone SHALL NOT invalidate, matching the
hardware contract that software flushes after modifying code. Low-RAM blocks
revalidate their words on each entry, so writes to low RAM are observed on the
next entry without relying on a flush.
ps1_docs/kernelbios/file-execute-and-flush-cache.md

#### Scenario: Flush after writing code

- **WHEN** software writes new instructions to RAM and then writes the cache-control register
- **THEN** subsequent fetches execute the new instructions

#### Scenario: Write without a flush

- **WHEN** software writes to RAM above the first 64 KiB without writing the cache-control register
- **THEN** already-cached code may continue to execute, as on hardware

#### Scenario: Low RAM write without a flush

- **WHEN** software patches instructions in the first 64 KiB of main RAM without writing the cache-control register
- **THEN** the next entry of a cached block covering those words revalidates them and executes the new instructions

#### Scenario: Reset and host load invalidate the cache

- **WHEN** the machine is reset or the host copies a PS-EXE into RAM
- **THEN** no previously cached block is reused for the changed memory

#### Scenario: Debugger write invalidates the cache

- **WHEN** the debugger writes new instructions to RAM while attached
- **THEN** no cached block built from the pre-write words is reused when scheduled execution resumes

#### Scenario: Flush inside a block

- **WHEN** an instruction inside a block writes the cache-control register
- **THEN** the block stops after that instruction and the next instruction is fetched from the new code

#### Scenario: Flush with unchanged words

- **WHEN** software writes the cache-control register without changing the block's instructions
- **THEN** the block may be reused and subsequent fetches execute the same instructions

### Requirement: Observation PCs are never executed inside a block

A cached block SHALL NOT contain an instruction at a registered observation PC.
A scheduled run SHALL stop before executing that instruction so the observer can
act.

#### Scenario: Sideload hook

- **WHEN** the next instruction is the PS-EXE sideload hook
- **THEN** the scheduled run stops before executing it and reports the stop to the caller

#### Scenario: BIOS TTY call site

- **WHEN** the next instruction is a registered BIOS TTY call site
- **THEN** the scheduled run stops before executing it so the TTY poller sees it

### Requirement: Blocks terminate at architecture-visible boundaries

A block SHALL end at a control transfer and its delay slot, at an I/O or
cache-flush store, at an instruction that takes an exception, and at a configured
maximum length. A block SHALL NOT continue executing after an exception or a
flush.

#### Scenario: I/O store ends the block

- **WHEN** an instruction stores to a device register
- **THEN** the block ends after that store so the machine can service the device effect immediately

#### Scenario: Exception ends the block

- **WHEN** a load, store, syscall, break, overflow, or coprocessor-unusable exception occurs
- **THEN** no later instruction in that block executes

#### Scenario: Maximum block length

- **WHEN** a straight-line sequence reaches the configured maximum block length
- **THEN** the block ends and the next instruction begins a new block

### Requirement: Load-delay specialization preserves load-delay semantics

When a load's delay slot does not read the destination register, the load result
MAY commit immediately. When the delay slot writes the destination register, the
earlier load SHALL be discarded. `LWL` and `LWR` SHALL merge against the value
the destination had before the load, including a pending load. ps1_docs/cpu/cpuspecifications.md

#### Scenario: Delay slot ignores the loaded register

- **WHEN** the instruction after a load reads a different register
- **THEN** the loaded value is visible immediately with no pending-load state

#### Scenario: Delay slot writes the loaded register

- **WHEN** the instruction after a load writes the load's destination
- **THEN** the earlier load never reaches the destination

#### Scenario: LWL and LWR merge base

- **WHEN** an LWL or LWR follows a load to the same register
- **THEN** the merge uses the pending value exactly as single-step execution does

### Requirement: Fastmem accesses match checked accesses

An access performed through the guest window SHALL return or store the same
value and consume the same cycles as the checked bus path, including RAM
mirrors, BIOS reads, scratchpad accesses, alignment faults, and load-delay
behavior. A direct access that cannot complete through the window SHALL take
the checked path and leave the block with pc, registers, pending loads, and
cycles exactly as the block interpreter.

#### Scenario: RAM load and store

- **WHEN** a generated RAM load or store runs through the window
- **THEN** the value or memory effect and the consumed cycles match the checked path

#### Scenario: RAM mirror alias

- **WHEN** the same physical RAM byte is accessed through a mirror alias
- **THEN** the window and the checked path observe the same value

#### Scenario: BIOS read

- **WHEN** a generated read targets BIOS ROM
- **THEN** the value matches the checked path and the consumed cycles include the documented ROM cost

#### Scenario: Scratchpad access

- **WHEN** a generated access targets the scratchpad through a valid alias
- **THEN** the value or memory effect and the one-cycle data cost match the checked path

#### Scenario: Misaligned access

- **WHEN** a generated access is misaligned for its width
- **THEN** it faults and raises the documented address exception rather than performing a host access

#### Scenario: Isolated cache mode

- **WHEN** COP0 `SR.IsC` is set and a generated memory access executes
- **THEN** the access observes the isolated i-cache behavior and matches the checked path's value or memory effect and cycles

#### Scenario: Device or unmapped access

- **WHEN** a generated access targets I/O or an unmapped address that is not directly accessible through the window
- **THEN** it completes exactly once through the checked path and the block stops with the architectural state and cycles of the block interpreter

### Requirement: A fastmem fault preserves the guest access

A window fault on a generated access SHALL patch that callsite to a checked slow
path, resume the same guest instruction, and complete exactly one access. The
fault SHALL NOT skip, duplicate, or partially apply the instruction.

#### Scenario: First I/O access

- **WHEN** a generated access first targets an I/O register
- **THEN** it faults once, the callsite is patched, subsequent executions use the checked path, and the value and cycles match the interpreter

#### Scenario: First scratchpad access

- **WHEN** a generated access first targets the scratchpad
- **THEN** it faults once, the callsite is patched, and subsequent executions use the checked path with the documented one-cycle cost and range checks

#### Scenario: Unmapped or KSEG2 access

- **WHEN** a generated access targets an unmapped address or KSEG2
- **THEN** the checked path raises the documented bus error and the host does not terminate

#### Scenario: BIOS write

- **WHEN** a generated store targets BIOS
- **THEN** the checked path discards the write without modifying BIOS

#### Scenario: Single application

- **WHEN** a faulting store is resumed through the slow path
- **THEN** the store is applied exactly once and no earlier partial effect remains

### Requirement: Fastmem patch state follows mapping generations

A pure guest flush MAY keep compiled code and patched callsites when the block
words and mapping are unchanged. A mapping change SHALL discard both.

#### Scenario: Pure flush with unchanged code

- **WHEN** software flushes the cache without changing instructions or mappings
- **THEN** compiled code may be reused and already-patched callsites do not fault again

#### Scenario: Mapping change

- **WHEN** the RAM or BIOS mirror mapping changes
- **THEN** compiled code built under the old mapping is discarded and patch marks are cleared

### Requirement: Fastmem falls back when unavailable

When the window is disabled or unavailable, the JIT SHALL use the checked fast
path and all suites SHALL pass.

#### Scenario: Fastmem disabled

- **WHEN** fastmem is disabled at run time
- **THEN** the JIT uses the checked fast path and guest state and cycles are unchanged

#### Scenario: No window

- **WHEN** the host cannot provide the window
- **THEN** the JIT uses the checked fast path

#### Scenario: JIT disabled

- **WHEN** the JIT is disabled
- **THEN** the window is not required for correct execution

### Requirement: Fastmem preserves device and observation boundaries

Fastmem SHALL NOT change block termination: a device-register store still sets
the immediate boundary and ends the block, a cache-flush store still ends the
block, and observation PCs, interrupt checks, and deadline checks are unchanged.

#### Scenario: Device-register store

- **WHEN** a generated store targets a device register
- **THEN** the device effect is applied, the block exits after the store, and the machine services the effect before the next block

#### Scenario: Cache-flush store

- **WHEN** a generated store targets the cache-control register
- **THEN** the block exits and the next instruction is fetched from the new code

#### Scenario: RAM store

- **WHEN** a generated store targets RAM
- **THEN** the block continues and no device boundary is raised

#### Scenario: Observation and interrupt checks

- **WHEN** a JIT block starts at an observation PC or with a pending interrupt
- **THEN** the existing stop and exception behavior is preserved

### Requirement: The block interpreter has a specialized execution path

Executing a cached block SHALL use a specialized path for common integer,
memory, branch, and jump operations while preserving the same architectural
state and cycles as single-step execution. The specialization SHALL be bounded
to compile-time width/sign memory classes, a local-state runner, and a runner
variant for the presence or absence of side exits; it SHALL NOT introduce a
template instantiation per opcode. `ps1_docs/cpu/cpuspecifications.md`

#### Scenario: Specialized path matches single-step execution

- **WHEN** a cached block containing ALU, shift, logic, immediate, branch, jump, load, and store instructions executes through the specialized path
- **THEN** the general registers, HI/LO, PC, pending-load state, exception state, and consumed cycles match the one-instruction path

#### Scenario: Load width and sign classes

- **WHEN** the block executes `LB`, `LBU`, `LH`, `LHU`, and `LW` at the same address
- **THEN** each instruction returns the value and sign extension that single-step execution produces

#### Scenario: Store width classes

- **WHEN** the block executes `SB`, `SH`, and `SW` at the same address
- **THEN** each instruction writes the same bytes and charges the same cycles as single-step execution

#### Scenario: Helper and exception boundaries synchronize state

- **WHEN** the specialized path reaches a complex operation, a device store, or an instruction that takes an exception
- **THEN** the architectural state visible to the helper or handler matches the one-instruction path at that instruction

#### Scenario: Block shape specialization

- **WHEN** a cached block has no side exits
- **THEN** it executes through the no-side-exit variant and matches single-step state and cycles

#### Scenario: Delay-slot and pending-load rules survive specialization

- **WHEN** a loaded register is read or written in its delay slot, or an `LWL`/`LWR` follows a load to the same register
- **THEN** the specialized path applies the same pending-load commit, cancellation, and merge rules as single-step execution

### Requirement: Interpreter specialization is selected without a semantic mode

The specialized path SHALL serve every scheduled block-interpreter run,
including runs with the JIT disabled, and the one-instruction path SHALL remain
available as the correctness reference. Enabling or disabling the JIT SHALL NOT
change whether the specialized path is used.

#### Scenario: JIT disabled

- **WHEN** the emulator runs a scheduled workload with the JIT disabled
- **THEN** blocks execute through the specialized interpreter and match the one-instruction path state

#### Scenario: JIT enabled fallback

- **WHEN** a cached block is not eligible for host-code compilation or the JIT is unavailable
- **THEN** it executes through the same specialized interpreter path

### Requirement: Block lookup is keyed by guest PC pages

The block cache SHALL locate resident blocks by guest segment alias and 64 KiB
physical page through a per-machine page pointer LUT, then match the exact guest
PC in a lazily allocated direct per-word slot array for that page. Each resident
page SHALL map every 4-byte instruction slot in the page directly to its block
slot index; lookup SHALL NOT linearly scan other blocks in the page. Unrelated
guest PCs SHALL NOT evict a resident block while free block slots exist. When
the slot table is full, allocation SHALL clear the evicted block's page slot
and retire its compiled span. A block rebuilt in place for changed generation
or words SHALL remain in its page slot.

#### Scenario: Same-page blocks coexist

- **WHEN** two blocks at different guest PCs share a 64 KiB page
- **THEN** both resolve through the page's direct slot array in O(1) and stay resident without evicting each other

#### Scenario: Segment aliases are distinct

- **WHEN** the same physical code is cached through different segment aliases
- **THEN** each alias has its own page pointer and direct block-slot identity with its own fetch costs

#### Scenario: Hash-colliding PCs do not thrash

- **WHEN** two loop PCs would have collided under the old direct-mapped hash
- **THEN** both stay compiled across repeated entries without per-entry recompilation or page-chain scanning

#### Scenario: Rebuild in place keeps page membership

- **WHEN** a resident block is rebuilt for changed words or a new code generation
- **THEN** its exact PC slot stays mapped to the same block slot and the old compiled span is retired before the new block is used

#### Scenario: Slot eviction unlinks old block

- **WHEN** the block table is full and a slot is evicted for a new guest PC
- **THEN** the old block's page slot is cleared so lookups for its PC no longer return the reused slot

#### Scenario: Page slot allocation is lazy

- **WHEN** no block has been cached in a guest page yet
- **THEN** the page's slot array is not allocated until the first block insert into that page

### Requirement: DMA writes retire cached RAM code

A DMA write to physical RAM that overlaps a word covered by a cached block
SHALL invalidate the cache generation before the CPU fetches again, so a block
built from the overwritten bytes is revalidated or rebuilt instead of executing
stale instructions. DMA writes to RAM words that no cached block has covered
SHALL NOT invalidate cached blocks. Direct CPU stores to RAM SHALL retain the
existing flush contract.

#### Scenario: CD-ROM DMA replaces cached instructions

- **WHEN** a cached block exists at a RAM address and a CD-ROM DMA transfer writes a new instruction word there
- **THEN** the next block lookup rebuilds the block from the new word and execution observes the new instruction

#### Scenario: Unrelated DMA does not invalidate cached code

- **WHEN** a DMA transfer writes RAM words that no cached block has covered
- **THEN** the code generation is unchanged and existing cached blocks remain valid

#### Scenario: CPU write without flush stays stale

- **WHEN** the CPU writes new instructions above the first 64 KiB of RAM without writing the cache-control register
- **THEN** already-cached code may continue to execute, as before

### Requirement: Pure wait loops fast-forward to the next scheduler deadline

A cached block whose taken branch targets its own first instruction and whose
instructions are side-effect-free SHALL fast-forward whole iterations to the
next scheduler deadline when an iteration leaves architectural state (general
registers, HI/LO, and pending loads) unchanged. The fast-forward SHALL consume
the same whole-iteration cycle total as repeated execution, SHALL NOT skip
side-effecting loads or writes, and SHALL leave devices to advance on their
scheduler deadlines.

#### Scenario: Poll loop skips a stable iteration

- **WHEN** a side-effect-free block ending in a taken branch to its own PC runs
  on the scheduled path and its architectural state after one iteration equals
  its state before the iteration
- **THEN** the runner advances cycles by whole loop iterations up to the CPU
  runner deadline and resumes the loop there

#### Scenario: Side-effecting loop is not skipped

- **WHEN** a polling block contains a store, a coprocessor/GTE write, a call,
  or a read from a side-effecting device register
- **THEN** the block executes normally without fast-forwarding

#### Scenario: Changing iteration is not skipped

- **WHEN** a polling block updates a loop counter or observes a changing value,
  so the architectural state after an iteration differs from before it
- **THEN** the block executes normally without fast-forwarding

#### Scenario: JIT and block paths preserve behavior

- **WHEN** the same polling program runs through the block interpreter and JIT
  paths
- **THEN** both exit the loop at the same scheduler event and reach the same
  architectural state as precise stepping

### Requirement: Cached RAM code follows i-cache line residency

Cached blocks SHALL model the R3000 i-cache's 256 direct-mapped 16-byte lines,
indexed by address bits [11:4] and tagged by physical address above bit 11.

#### Scenario: CPU write without flush stays stale on a resident line

- **WHEN** the CPU writes a new instruction over a cached RAM block without a
  code-generation change and no intervening fetch replaces its i-cache line
- **THEN** the next lookup reuses the cached block and executes its old
  instruction words

#### Scenario: Evicted line refetches changed RAM code

- **WHEN** another fetch with the same line index and a different physical tag
  replaces a cached block's line, and the CPU has written new instructions at
  that block's address
- **THEN** the next block entry refetches the line, compares the changed words,
  rebuilds the block from RAM, and executes the new instructions

#### Scenario: Code-generation changes clear lines

- **WHEN** a FlushCache, DMA invalidation, or reset changes the code generation
- **THEN** all i-cache line tags are cleared and cached blocks revalidate from
  RAM when next entered

### Requirement: Chained and single-step fetches honor i-cache lines

Chained interpreter and JIT transitions SHALL only use a successor whose
recorded i-cache epoch matches the cache. Single-step instruction fetches SHALL
occupy the same line tags as cached block entries.

#### Scenario: Single-step fetch evicts a conflicting line

- **WHEN** a single-step instruction fetch uses the same line index with a
  different physical tag
- **THEN** a previously cached block on that line revalidates against RAM on
  its next entry

#### Scenario: Chained successor with an evicted line falls back to lookup

- **WHEN** an interpreter or JIT chained transition predicts a successor whose
  recorded i-cache epoch no longer matches the cache epoch
- **THEN** the transition falls back to block lookup to refresh line state
  before executing the successor
