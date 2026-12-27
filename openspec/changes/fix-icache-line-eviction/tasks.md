# Tasks

- [x] 1. Track direct-mapped i-cache line tags and epoch in `CodeCache`.
- [x] 2. Revalidate cached block words on line refill in `code_cache_lookup`
  while keeping resident-line stale behavior.
- [x] 3. Validate the i-cache epoch on interpreter and JIT chained transitions,
  and update line tags for single-step fetches.
- [x] 4. Add regression coverage for resident stale lines, block-entry line
  eviction, and single-step line eviction.
- [x] 5. Verify Castlevania: Symphony of the Night starts a new save past Now
  Loading with the block cache and JIT enabled, and with JIT disabled.
- [x] 6. Run the full slopstation ctest set and the PeterLemon CPU suite.
