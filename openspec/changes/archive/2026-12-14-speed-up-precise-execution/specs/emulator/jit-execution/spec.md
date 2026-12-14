# Spec Delta

## MODIFIED Requirements

### Requirement: JIT executes only eligible cached blocks

The JIT SHALL execute only blocks built from main RAM or read-only BIOS ROM that
contain no observation PC and no unresolved load-delay state at the block
boundary. Main-RAM blocks in the first 64 KiB of physical RAM SHALL revalidate
their instruction words before entry and SHALL not be entered through the
unvalidated chain fast path. Every fetch from the scratchpad, I/O, or another
non-cacheable region SHALL use the existing single-step or block-interpreter
path.

#### Scenario: Eligible RAM block

- **WHEN** the next block was built from main RAM and contains no observation PC or boundary pending load
- **THEN** the JIT may execute it after the hot threshold

#### Scenario: Eligible BIOS ROM block

- **WHEN** the next block was built from read-only BIOS ROM and contains no observation PC or boundary pending load
- **THEN** the JIT may execute it after the hot threshold and the block charges the fetch cost of the BIOS address it was built from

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
