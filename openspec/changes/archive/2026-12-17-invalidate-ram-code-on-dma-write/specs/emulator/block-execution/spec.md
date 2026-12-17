## ADDED Requirements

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
