# block-execution Specification Delta

## ADDED Requirements

### Requirement: Block lookup is keyed by guest PC pages

The block cache SHALL locate resident blocks by guest segment alias and 64 KiB
physical page through a per-machine page LUT, then match the exact guest PC in
that page's resident chain. Unrelated guest PCs SHALL NOT evict a resident
block while free block slots exist. When the slot table is full, allocation
SHALL unlink an evicted block from its page chain and retire its compiled span.
A block rebuilt in place for changed generation or words SHALL remain in its
page chain.

#### Scenario: Same-page blocks coexist

- **WHEN** two blocks at different guest PCs share a 64 KiB page
- **THEN** both resolve through the page chain and stay resident without evicting each other

#### Scenario: Segment aliases are distinct

- **WHEN** the same physical code is cached through different segment aliases
- **THEN** each alias has its own page-LUT entry and block identity with its own fetch costs

#### Scenario: Hash-colliding PCs do not thrash

- **WHEN** two loop PCs would have collided under the old direct-mapped hash
- **THEN** both stay compiled across repeated entries without per-entry recompilation

#### Scenario: Rebuild in place keeps page membership

- **WHEN** a resident block is rebuilt for changed words or a new code generation
- **THEN** its slot stays linked in the page chain and the old compiled span is retired before the new block is used

#### Scenario: Slot eviction unlinks old block

- **WHEN** the block table is full and a slot is evicted for a new guest PC
- **THEN** the old block is removed from its page chain so lookups for its PC no longer return the reused slot
