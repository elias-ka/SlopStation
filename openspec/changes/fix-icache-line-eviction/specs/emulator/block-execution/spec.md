# Spec Delta

## ADDED Requirements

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
