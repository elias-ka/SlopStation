# jit-execution Specification Delta

## ADDED Requirements

### Requirement: Dynamic fastmem accesses share one slow stub

Each dynamic fastmem load or store SHALL emit one out-of-line slow-memory stub
per access. Both a width-alignment failure branch and a patched fault-handler
jump slot SHALL target that single stub. The slow stub SHALL spill the
pre-access register cache, complete the access through the checked helper,
preserve exact cycles and architectural state, and return through the shared
block epilogue.

#### Scenario: Misaligned access uses the slow stub

- **WHEN** a generated dynamic fastmem access is misaligned for its width
- **THEN** it branches to the out-of-line slow stub, raises the documented
  address exception, and matches block-interpreter state and cycles

#### Scenario: Fault handler patches to the slow stub

- **WHEN** a generated dynamic fastmem access faults through the guest window
- **THEN** the fault handler patches the access slot to the same slow stub and
  the access completes exactly once with the checked bus behavior

#### Scenario: Load commit keeps the pre-access cache snapshot

- **WHEN** a dynamic fastmem load result commits into the block register cache
- **THEN** the slow stub still has the pre-access cached guest-register values
  to spill if the load takes the slow path

#### Scenario: Load data cost branch

- **WHEN** a dynamic fastmem load completes through the window
- **THEN** RAM and BIOS data costs converge at the load commit point and match
  the checked path's cycle accounting
