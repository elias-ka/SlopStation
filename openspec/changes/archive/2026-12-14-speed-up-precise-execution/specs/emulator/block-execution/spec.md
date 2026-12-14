# Spec Delta

## MODIFIED Requirements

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
