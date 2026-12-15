# Proposal

## Why

Block lookup currently hashes the guest PC into a fixed 16,384-entry
direct-mapped table, so unrelated PCs can collide and evict each other's
compiled blocks. That is not a stable guest-PC-keyed cache: two loop blocks
with colliding hash slots recompile on every entry, and cache behavior depends
on the hash function rather than which guest pages hold live code.

The cache should index blocks by the guest PC's segment alias and 64 KiB
physical page, with a per-page chain of resident blocks checked by exact PC.
Resident blocks then survive unrelated lookups, and eviction/reclaim becomes
explicit rather than an accidental hash collision.

## What Changes

- Add a per-machine block-page LUT with one head index for each KUSEG/KSEG0/
  KSEG1 alias and 64 KiB physical page.
- Store resident blocks in per-page index chains; lookup finds blocks by exact
  guest PC.
- Allocate block slots from a free list, with a round-robin eviction cursor
  only when the 16,384-slot table is full. Evicting or rebuilding a block
  unlinks it from its page chain and retires its existing compiled span.
- Keep trace mode, generation/word revalidation, low-RAM revalidation, and
  pure-flush reuse behavior; a block rebuilt in place remains in its page chain.
- Update the span-reclaim churn test to expect colliding-hash loop blocks to
  stay compiled instead of being recompiled every entry.
