# block-execution Specification Delta

## MODIFIED Requirements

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
